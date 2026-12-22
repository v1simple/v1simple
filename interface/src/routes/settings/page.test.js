import { fireEvent, render, screen, waitFor, within } from '@testing-library/svelte';
import { afterEach, describe, expect, it, vi } from 'vitest';

import * as settingsLazyComponents from '#lib/features/settings/settingsLazyComponents.js';
import { retainDeviceSettings } from '#lib/stores/deviceSettings.svelte.js';
import { apiFixtureMatchers, installFetchMock, jsonResponse } from '../../test/fetch-mock.js';
import Page from './+page.svelte';

const defaultSlots = [
    {
        index: 0,
        ssid: 'HomeWifi',
        label: 'Garage',
        priority: 0,
        hasPassword: true,
        lastConnectedAtSec: 100,
        configured: true
    },
    {
        index: 1,
        ssid: 'PhoneHotspot',
        label: 'Phone',
        priority: 1,
        hasPassword: true,
        lastConnectedAtSec: 50,
        configured: true
    },
    {
        index: 2,
        ssid: '',
        label: '',
        priority: 2,
        hasPassword: false,
        lastConnectedAtSec: 0,
        configured: false
    },
    {
        index: 3,
        ssid: '',
        label: '',
        priority: 3,
        hasPassword: false,
        lastConnectedAtSec: 0,
        configured: false
    }
];

function jsonBodies(fetchMock, url, method = 'POST') {
    return fetchMock.mock.calls
        .filter(([requestUrl, init]) => requestUrl === url && (init?.method || 'GET') === method)
        .map(([, init]) => JSON.parse(init?.body || '{}'));
}

function rejectUnexpectedRequest({ method, url }) {
    const path = new URL(String(url), 'http://v1simple.test').pathname;
    throw new Error(`Unexpected settings fixture request: ${method} ${path}`);
}

function installDefaultFetch(
    overrides = [],
    { slots = defaultSlots, wifiStatus = undefined } = {}
) {
    const wifiStatusMatchers =
        wifiStatus === undefined
            ? apiFixtureMatchers('wifi_status_default')
            : [
                  {
                      method: 'GET',
                      match: '/api/wifi/status',
                      respond: jsonResponse(wifiStatus)
                  }
              ];
    return installFetchMock(
        [
            ...overrides,
            ...wifiStatusMatchers,
            {
                method: 'GET',
                match: '/api/device/settings',
                respond: jsonResponse({ ap_ssid: 'V1', ap_password: '********',
                    autoPowerOffMinutes: 0, apTimeoutMinutes: 0 })
            },
            { method: 'GET', match: '/api/wifi/networks', respond: jsonResponse({ slots }) },
            {
                method: 'GET',
                match: '/api/wifi/scan',
                respond: jsonResponse({ scanning: false, networks: [] })
            },
            {
                method: 'GET',
                match: '/api/status',
                respond: jsonResponse({ time: { valid: false } })
            },
            {
                method: 'POST',
                match: '/api/device/settings',
                respond: jsonResponse({ success: true })
            },
            { method: 'POST', match: '/api/wifi/enable', respond: jsonResponse({ success: true }) },
            {
                method: 'POST',
                match: '/api/wifi/disconnect',
                respond: jsonResponse({ success: true })
            },
            {
                method: 'POST',
                match: '/api/wifi/scan',
                respond: jsonResponse({ scanning: false, networks: [] })
            },
            {
                method: 'POST',
                match: (url) => url === '/api/wifi/networks/delete',
                respond: jsonResponse({ success: true })
            },
            {
                method: 'POST',
                match: (url) => url === '/api/wifi/networks/test',
                respond: jsonResponse({ success: true })
            },
            {
                method: 'POST',
                match: (url) => url === '/api/wifi/networks',
                respond: jsonResponse({ success: true, index: 0 })
            },
            {
                method: 'POST',
                match: (url) => url === '/api/wifi/networks/priorities',
                respond: jsonResponse({ success: true })
            }
        ],
        rejectUnexpectedRequest
    );
}

async function selectRestoreFile(contents, name = 'backup.json') {
    await screen.findByRole('button', { name: /restore from backup/i });
    const input = document.querySelector('input[type="file"]');
    expect(input).not.toBeNull();
    const file = new File([contents], name, { type: 'application/json' });
    await fireEvent.change(input, { target: { files: [file] } });
    return file;
}

async function startRestore(contents, name = 'backup.json') {
    await selectRestoreFile(contents, name);
    await fireEvent.click(await screen.findByRole('button', { name: /restore from backup/i }));
}

async function openManualEditor() {
    const buttons = await screen.findAllByRole('button', { name: /enter manually/i });
    await fireEvent.click(buttons[0]);
    await screen.findByText('Add Saved Network');
}

async function openScanModal() {
    const buttons = await screen.findAllByRole('button', { name: /pick from scan/i });
    await fireEvent.click(buttons[0]);
    await screen.findByText('Pick WiFi Network to Save');
}

async function performSavedWifiOperation(operation) {
    if (operation === 'manual save') {
        await openManualEditor();
        await fireEvent.input(screen.getByLabelText('SSID'), { target: { value: 'New network' } });
        const save = screen.getByRole('button', { name: /^Save$/ });
        expect(save).toBeEnabled();
        await fireEvent.click(save);
    } else if (operation === 'scan save') {
        await openScanModal();
        await fireEvent.click(await screen.findByRole('button', { name: /Open network/ }));
        await fireEvent.click(screen.getByRole('button', { name: /^Save Network$/ }));
    } else if (operation === 'reorder') {
        await fireEvent.click(screen.getByRole('button', { name: 'Move PhoneHotspot up' }));
    } else if (operation === 'restore') {
        await startRestore(JSON.stringify({ _type: 'v1simple_backup', _version: 1 }));
    } else {
        const card = screen.getByText('WiFi Client').closest('.surface-card');
        await fireEvent.click(card.querySelector('input[type="checkbox"]'));
    }
}

const wifiStatusMutationPaths = ['manual save', 'scan save', 'delete', 'restore', 'disconnect'];
const connectedWifiStatus = {
    enabled: true,
    state: 'connected',
    connectedSSID: 'HomeWifi',
    connectedSlotIndex: 0,
    rssi: -48
};

function wifiClientToggle() {
    return screen.getByText('WiFi Client').closest('.surface-card').querySelector('input[type="checkbox"]');
}

async function performWifiStatusMutation(operation) {
    if (operation === 'manual save') {
        await fireEvent.click(screen.getAllByRole('button', { name: 'Edit' })[0]);
        await fireEvent.input(screen.getByLabelText('SSID'), { target: { value: 'ReplacementWifi' } });
        await fireEvent.click(screen.getByRole('button', { name: /^Save$/ }));
    } else if (operation === 'scan save') {
        await openScanModal();
        // An existing SSID updates its active slot, including its password.
        await fireEvent.click(await screen.findByRole('button', { name: /HomeWifi.*dBm/ }));
        await fireEvent.input(screen.getByLabelText('Password'), { target: { value: 'placeholder' } });
        await fireEvent.click(screen.getByRole('button', { name: /^Save Network$/ }));
    } else if (operation === 'delete') {
        await fireEvent.click(screen.getAllByRole('button', { name: 'Delete' })[0]);
    } else if (operation === 'restore') {
        await startRestore(JSON.stringify({ _type: 'v1simple_backup', _version: 1, wifiClientEnabled: false }));
    } else {
        await fireEvent.click(screen.getByRole('button', { name: 'Disconnect' }));
    }
}

function installWifiStatusMutationFetch(operation, {
    pendingStatus = false,
    outcome = 'success',
    pendingMutation = null
} = {}) {
    const oldStatus = Promise.withResolvers();
    const state = { committed: false, statusReads: 0, mutations: 0 };
    const mutationUrl = {
        'manual save': '/api/wifi/networks',
        'scan save': '/api/wifi/networks',
        delete: '/api/wifi/networks/delete',
        restore: '/api/settings/restore',
        disconnect: '/api/wifi/disconnect'
    }[operation];
    const fetchMock = installDefaultFetch([
        { method: 'GET', match: '/api/wifi/status', respond: () => {
            state.statusReads += 1;
            if (pendingStatus && state.statusReads === 2) return oldStatus.promise;
            return jsonResponse(!state.committed ? connectedWifiStatus : {
                enabled: operation !== 'restore',
                state: operation === 'restore' ? 'disabled' : 'disconnected'
            });
        } },
        { method: 'GET', match: '/api/wifi/networks', respond: () => {
            const slots = state.committed && operation === 'delete'
                ? defaultSlots.map((slot) => slot.index === 0 ? { ...slot, ssid: '', label: '', configured: false } : slot)
                : defaultSlots;
            return jsonResponse({ slots });
        } },
        { method: 'POST', match: (url) => url === mutationUrl, respond: () => {
            state.mutations += 1;
            if (pendingMutation) return pendingMutation.promise;
            // A server can commit even when its reply is lost or unsuccessful.
            state.committed = true;
            if (outcome === 'transport error') throw new Error('mutation reply lost');
            return jsonResponse({ success: outcome === 'success' }, outcome === 'HTTP error' ? 500 : 200);
        } },
        { method: 'POST', match: '/api/wifi/scan', respond: jsonResponse({
            scanning: false,
            networks: [{ ssid: 'HomeWifi', secure: true, rssi: -35 }]
        }) }
    ]);
    vi.stubGlobal('confirm', vi.fn(() => true));
    return { fetchMock, oldStatus, state };
}

async function expectReconciledWifiStatus(operation) {
    await waitFor(() => {
        expect(screen.queryByRole('button', { name: 'Disconnect' })).not.toBeInTheDocument();
        expect(screen.queryByText(/Connected to HomeWifi •/)).not.toBeInTheDocument();
        if (operation === 'restore') expect(wifiClientToggle()).not.toBeChecked();
        else expect(wifiClientToggle()).toBeChecked();
    });
    expect(screen.getByText(operation === 'restore'
        ? /WiFi client is disabled/i
        : 'Saved networks will be tried in priority order while AP stays online.')).toBeInTheDocument();
}

describe('settings route page', () => {
    afterEach(() => {
        vi.useRealTimers();
        vi.restoreAllMocks();
        vi.unstubAllGlobals();
    });

    it('rejects a manual SSID exceeding 32 UTF-8 bytes and enables saving when corrected', async () => {
        const fetchMock = installDefaultFetch();
        render(Page);
        await openManualEditor();
        const ssid = screen.getByLabelText('SSID');
        const saveButton = screen.getByRole('button', { name: 'Save' });
        await fireEvent.input(ssid, { target: { value: 'a'.repeat(31) + 'é' } });
        expect(screen.getByText('The network name can be at most 32 bytes.')).toBeInTheDocument();
        expect(saveButton).toBeDisabled();
        await fireEvent.click(saveButton);
        expect(jsonBodies(fetchMock, '/api/wifi/networks')).toEqual([]);
        await fireEvent.input(ssid, { target: { value: 'a'.repeat(30) + 'é' } });
        expect(saveButton).toBeEnabled();
        expect(screen.queryByText('The network name can be at most 32 bytes.')).not.toBeInTheDocument();
    });

    it('uses a generic connecting message when status has not identified the pending network', async () => {
        installDefaultFetch([], { wifiStatus: { enabled: true, state: 'connecting', savedSSID: 'HomeWifi' } });
        const { unmount } = render(Page);
        await screen.findByText('Connecting to WiFi...');
        expect(screen.queryByText('Connecting to HomeWifi...')).not.toBeInTheDocument();
        expect(screen.queryByText('Connecting')).not.toBeInTheDocument();
        unmount();
    });

    it('loads settings, wifi status, and saved network slots', async () => {
        const fetchMock = installDefaultFetch();
        const { unmount } = render(Page);

        await screen.findByText('Settings');
        await screen.findByText('Saved Networks');
        await screen.findByText('Garage');
        await screen.findByText('Phone');
        await screen.findByText('Slot 3: Empty slot');
        expect(screen.getAllByText(/connected previously/i)).toHaveLength(2);
        expect(screen.queryByText(/last connected \d+s/i)).not.toBeInTheDocument();
        expect(fetchMock.mock.calls.some(([url]) => url === '/api/device/settings')).toBe(true);
        expect(fetchMock.mock.calls.some(([url]) => url === '/api/wifi/status')).toBe(true);
        expect(fetchMock.mock.calls.some(([url]) => url === '/api/wifi/networks')).toBe(true);
        expect(screen.queryByText('Bluetooth Proxy')).not.toBeInTheDocument();

        unmount();
    });

    it('preserves the legacy AP timeout without offering an ineffective control', async () => {
        let apName = 'V1';
        const fetchMock = installDefaultFetch([
            {
                method: 'GET',
                match: '/api/device/settings',
                respond: () => jsonResponse({
                    ap_ssid: apName,
                    ap_password: '********',
                    autoPowerOffMinutes: 30,
                    apTimeoutMinutes: 15
                })
            },
            {
                method: 'POST',
                match: '/api/device/settings',
                respond: ({ init }) => {
                    apName = init.body.get('ap_ssid');
                    return jsonResponse({ success: true });
                }
            }
        ]);
        const { unmount } = render(Page);

        try {
            const name = await screen.findByLabelText('AP Name');
            expect(screen.queryByRole('checkbox', {
                name: /disable ap inactivity timeout/i
            })).not.toBeInTheDocument();
            expect(screen.queryByLabelText('Auto-off after (minutes)')).not.toBeInTheDocument();
            expect(screen.queryByText(/AP will turn off after/i)).not.toBeInTheDocument();
            expect(screen.getByText(/returns to normal mode after 10 idle minutes or 30 minutes total/i))
                .toBeInTheDocument();

            await fireEvent.input(name, { target: { value: 'UpdatedAP' } });
            await fireEvent.click(screen.getByRole('button', { name: /save settings/i }));
            await screen.findByText('Settings saved! New AP credentials apply the next time the AP starts.');
            const post = fetchMock.mock.calls.find(([url, init]) =>
                url === '/api/device/settings' && init?.method === 'POST');
            expect(Object.fromEntries(post[1].body)).toEqual({
                ap_ssid: 'UpdatedAP',
                ap_password_action: 'keep'
            });
            expect(name).toHaveValue('UpdatedAP');
        } finally {
            unmount();
        }
    });

    it('shows load error when settings endpoint fails', async () => {
        installFetchMock(
            [
                {
                    method: 'GET',
                    match: '/api/device/settings',
                    respond: () => Promise.reject(new Error('boom'))
                },
                {
                    method: 'GET',
                    match: '/api/wifi/status',
                    respond: jsonResponse({ enabled: false, state: 'disabled' })
                },
                {
                    method: 'GET',
                    match: '/api/wifi/networks',
                    respond: jsonResponse({ slots: [] })
                },
                {
                    method: 'GET',
                    match: '/api/status',
                    respond: jsonResponse({ time: { valid: false } })
                }
            ],
            jsonResponse({})
        );
        const { unmount } = render(Page);

        await screen.findByText('Failed to load settings');
        unmount();
    });

    it.each([
        ['connection failure', false],
        ['API failure', true]
    ])('requires a successful settings retry after %s before saving', async (failure, disablePowerOff) => {
        let reads = 0;
        let device = {
            ap_ssid: 'OriginalAP', ap_password: '********',
            autoPowerOffMinutes: 30, apTimeoutMinutes: 15
        };
        const fetchMock = installDefaultFetch([
            {
                method: 'GET',
                match: '/api/device/settings',
                respond: () => {
                    if (++reads <= 2) {
                        return failure === 'connection failure'
                            ? Promise.reject(new Error('settings unavailable'))
                            : jsonResponse({ error: 'settings unavailable' }, 500);
                    }
                    return jsonResponse(device);
                }
            },
            {
                method: 'POST',
                match: '/api/device/settings',
                respond: ({ init }) => {
                    device = {
                        ...device,
                        ap_ssid: init.body.get('ap_ssid'),
                        autoPowerOffMinutes: Number(init.body.get('autoPowerOffMinutes') ??
                            device.autoPowerOffMinutes)
                    };
                    return jsonResponse({ success: true });
                }
            }
        ]);
        const { unmount } = render(Page);

        await screen.findByText('Failed to load settings');
        const save = screen.getByRole('button', { name: /save settings/i });
        expect(save).toBeDisabled();
        expect(screen.getByLabelText('AP Name')).toBeDisabled();
        expect(screen.getByLabelText(/minutes after disconnect/i)).toBeDisabled();
        await fireEvent.click(save);
        expect(fetchMock.mock.calls.some(([url, init]) =>
            url === '/api/device/settings' && init?.method === 'POST')).toBe(false);
        await screen.findByText('Garage');
        expect(screen.getByRole('button', { name: /download backup/i })).toBeEnabled();

        await fireEvent.click(screen.getByRole('button', { name: /retry settings/i }));
        await screen.findByRole('button', { name: /retry settings/i });
        expect(screen.getByText('Failed to load settings')).toBeInTheDocument();
        expect(screen.getByRole('button', { name: /save settings/i })).toBeDisabled();
        await fireEvent.click(screen.getByRole('button', { name: /retry settings/i }));
        await screen.findByDisplayValue('OriginalAP');
        expect(screen.queryByText('Failed to load settings')).not.toBeInTheDocument();
        expect(screen.getByLabelText(/minutes after disconnect/i)).toHaveValue(30);

        await fireEvent.input(screen.getByLabelText('AP Name'), { target: { value: 'ChosenAP' } });
        await fireEvent.input(screen.getByLabelText('AP Password'), {
            target: { value: 'ChosenPassword' }
        });
        if (disablePowerOff) {
            await fireEvent.input(screen.getByLabelText(/minutes after disconnect/i), {
                target: { value: '0' }
            });
        }
        await fireEvent.click(screen.getByRole('button', { name: /save settings/i }));
        await screen.findByText('Settings saved! New AP credentials apply the next time the AP starts.');
        const posts = fetchMock.mock.calls.filter(([url, init]) =>
            url === '/api/device/settings' && init?.method === 'POST');
        expect(posts).toHaveLength(1);
        expect(Object.fromEntries(posts[0][1].body)).toEqual({
            ap_ssid: 'ChosenAP',
            ap_password_action: 'replace',
            ap_password: 'ChosenPassword',
            ...(disablePowerOff && { autoPowerOffMinutes: '0' })
        });

        unmount();
    });

    it('shows WiFi status load errors in the page alert', async () => {
        installFetchMock(
            [
                {
                    method: 'GET',
                    match: '/api/device/settings',
                    respond: jsonResponse({ ap_ssid: 'V1', ap_password: '********',
                        autoPowerOffMinutes: 0, apTimeoutMinutes: 0 })
                },
                {
                    method: 'GET',
                    match: '/api/wifi/status',
                    respond: jsonResponse({ error: 'bad wifi' }, 500)
                },
                {
                    method: 'GET',
                    match: '/api/wifi/networks',
                    respond: jsonResponse({ slots: defaultSlots })
                },
                {
                    method: 'GET',
                    match: '/api/status',
                    respond: jsonResponse({ time: { valid: false } })
                }
            ],
            jsonResponse({})
        );
        const { unmount } = render(Page);

        await screen.findByText('Failed to load WiFi status');
        expect(screen.getByText('Settings')).toBeInTheDocument();

        unmount();
    });

    it('manual add dialog accepts label, SSID, password, and priority', async () => {
        const fetchMock = installDefaultFetch();
        const { unmount } = render(Page);

        await openManualEditor();
        await fireEvent.input(screen.getByLabelText('Label'), { target: { value: 'Car hotspot' } });
        await fireEvent.input(screen.getByLabelText('SSID'), { target: { value: 'CarAP' } });
        await fireEvent.input(screen.getByLabelText('Password'), {
            target: { value: 'secret123' }
        });
        await fireEvent.input(screen.getByLabelText('Priority'), { target: { value: '0' } });
        await fireEvent.click(screen.getByRole('button', { name: /^Save$/i }));

        await screen.findByText('Saved CarAP');
        const bodies = jsonBodies(fetchMock, '/api/wifi/networks');
        expect(bodies.at(-1)).toMatchObject({
            ssid: 'CarAP',
            label: 'Car hotspot',
            password: 'secret123',
            priority: 0
        });

        unmount();
    });

    it('manual add keeps exact whitespace-only SSID bytes valid', async () => {
        const fetchMock = installDefaultFetch();
        const { unmount } = render(Page);

        await openManualEditor();
        const ssid = screen.getByLabelText('SSID');
        const save = screen.getByRole('button', { name: /^Save$/i });
        expect(save).toBeDisabled();

        await fireEvent.input(ssid, { target: { value: 'OrdinaryNetwork' } });
        expect(save).toBeEnabled();
        await fireEvent.input(ssid, { target: { value: '   ' } });
        expect(save).toBeEnabled();
        await fireEvent.click(save);

        await waitFor(() => {
            expect(jsonBodies(fetchMock, '/api/wifi/networks').at(-1)?.ssid).toBe('   ');
        });

        unmount();
    });

    it('toggles saved-network password visibility in the manual editor', async () => {
        installDefaultFetch();
        const { unmount } = render(Page);

        await openManualEditor();
        const password = screen.getByLabelText('Password');
        expect(password).toHaveAttribute('type', 'password');

        await fireEvent.click(screen.getByRole('button', { name: /^Show$/i }));
        expect(password).toHaveAttribute('type', 'text');

        await fireEvent.click(screen.getByRole('button', { name: /^Hide$/i }));
        expect(password).toHaveAttribute('type', 'password');

        unmount();
    });

    it('edit dialog keeps an existing password when password is left blank', async () => {
        const fetchMock = installDefaultFetch();
        const { unmount } = render(Page);

        await screen.findByText('Garage');
        await fireEvent.click(screen.getAllByRole('button', { name: /^Edit$/i })[0]);
        await screen.findByText('Edit Saved Network');
        await fireEvent.input(screen.getByLabelText('Label'), {
            target: { value: 'Garage Updated' }
        });
        await fireEvent.click(screen.getByRole('button', { name: /^Save$/i }));

        await screen.findByText('Saved HomeWifi');
        const body = jsonBodies(fetchMock, '/api/wifi/networks').at(-1);
        expect(body).toMatchObject({
            index: 0,
            ssid: 'HomeWifi',
            expectedSsid: 'HomeWifi',
            label: 'Garage Updated'
        });
        expect(body).not.toHaveProperty('password');
        expect(body).not.toHaveProperty('priority');

        unmount();
    });

    it('keeps credentials added elsewhere while a same-SSID label edit is open', async () => {
        let savedPassword;
        const slots = defaultSlots.map((slot) => slot.index === 0 ? { ...slot, hasPassword: false } : slot);
        const fetchMock = installDefaultFetch([
            { method: 'POST', match: '/api/wifi/networks', respond: ({ init }) => {
                const body = JSON.parse(init.body);
                if (Object.hasOwn(body, 'password')) savedPassword = body.password;
                return jsonResponse({ success: true, index: 0 });
            } }
        ], { slots });
        const { unmount } = render(Page);
        try {
            const garage = (await screen.findByText('Garage')).closest('.rounded-box');
            await fireEvent.click(within(garage).getByRole('button', { name: 'Edit' }));
            savedPassword = 'replacement-password';
            await fireEvent.input(screen.getByLabelText('Label'), { target: { value: 'Updated garage' } });
            await fireEvent.click(within(screen.getByRole('dialog')).getByRole('button', { name: 'Save', exact: true }));
            await screen.findByText('Saved HomeWifi');
            expect(jsonBodies(fetchMock, '/api/wifi/networks')).toEqual([
                { index: 0, expectedSsid: 'HomeWifi', ssid: 'HomeWifi', label: 'Updated garage', expectedLabel: 'Garage' }
            ]);
            expect(savedPassword).toBe('replacement-password');
        } finally { unmount(); }
    });

    it('preserves a saved label when a second open editor changes only the password', async () => {
        const slots = defaultSlots.map((slot) => ({ ...slot }));
        let password = '<old-test-password>';
        const fetchMock = installDefaultFetch([
            { method: 'GET', match: '/api/wifi/networks', respond: () => jsonResponse({ slots }) },
            { method: 'POST', match: '/api/wifi/networks', respond: ({ init }) => {
                const body = JSON.parse(init.body);
                if (Object.hasOwn(body, 'label')) slots[body.index].label = body.label;
                if (Object.hasOwn(body, 'password')) password = body.password;
                return jsonResponse({ success: true, index: body.index });
            } }
        ]);
        const first = render(Page);
        const second = render(Page);
        try {
            const a = within(first.container);
            const b = within(second.container);
            for (const page of [a, b]) {
                const card = (await page.findByText('Garage')).closest('.rounded-box');
                await fireEvent.click(within(card).getByRole('button', { name: 'Edit' }));
            }
            await fireEvent.input(a.getByLabelText('Label'), { target: { value: 'Driveway' } });
            await fireEvent.click(within(a.getByRole('dialog')).getByRole('button', { name: 'Save', exact: true }));
            await a.findByText('Saved HomeWifi');
            await fireEvent.input(b.getByLabelText('Password'), { target: { value: '<new-test-password>' } });
            await fireEvent.click(within(b.getByRole('dialog')).getByRole('button', { name: 'Save', exact: true }));
            await b.findByText('Saved HomeWifi');
            expect(jsonBodies(fetchMock, '/api/wifi/networks')).toEqual([
                { index: 0, expectedSsid: 'HomeWifi', ssid: 'HomeWifi', label: 'Driveway', expectedLabel: 'Garage' },
                { index: 0, expectedSsid: 'HomeWifi', ssid: 'HomeWifi', password: '<new-test-password>' }
            ]);
            expect(slots[0].label).toBe('Driveway');
            expect(password).toBe('<new-test-password>');
        } finally {
            first.unmount();
            second.unmount();
        }
    });

    it.each(['', '<new-test-password>'])('opens the saved entry before a manual Add can change its credentials (%j)', async (password) => {
        const fetchMock = installDefaultFetch();
        const { unmount } = render(Page);
        try {
            await openManualEditor();
            await fireEvent.input(screen.getByLabelText('SSID'), { target: { value: 'HomeWifi' } });
            await fireEvent.input(screen.getByLabelText('Password'), { target: { value: password } });
            let dialog = within(screen.getByRole('dialog'));
            const add = dialog.getByRole('button', { name: 'Save' });
            expect(add).toBeDisabled();
            await fireEvent.click(add);
            expect(jsonBodies(fetchMock, '/api/wifi/networks')).toHaveLength(0);
            await fireEvent.click(dialog.getByRole('button', { name: 'Edit saved network' }));
            dialog = within(screen.getByRole('dialog', { name: 'Edit Saved Network' }));
            expect(dialog.getByLabelText('Label')).toHaveValue('Garage');
            expect(dialog.getByLabelText('Password')).toHaveValue(password);
            expect(dialog.getByLabelText('Password')).toHaveAttribute('placeholder', 'Leave blank to keep saved password');
            await fireEvent.click(dialog.getByRole('button', { name: 'Save' }));
            await screen.findByText('Saved HomeWifi');
            expect(jsonBodies(fetchMock, '/api/wifi/networks')).toEqual([{
                index: 0, ssid: 'HomeWifi', expectedSsid: 'HomeWifi', ...(password ? { password } : {})
            }]);
        } finally { unmount(); }
    });

    it('retains a conflicting label draft and reopens with the newer label for an explicit clear', async () => {
        const slots = defaultSlots.map((slot) => ({ ...slot }));
        const fetchMock = installDefaultFetch([
            { method: 'GET', match: '/api/wifi/networks', respond: () => jsonResponse({ slots }) },
            { method: 'POST', match: '/api/wifi/networks', respond: ({ init }) => {
                const body = JSON.parse(init.body);
                if (body.expectedLabel !== slots[0].label) {
                    return jsonResponse({ success: false, error: 'network_label_changed' }, 409);
                }
                slots[0].label = body.label || 'Saved';
                return jsonResponse({ success: true, index: 0, label: slots[0].label });
            } }
        ]);
        const { unmount } = render(Page);
        try {
            await fireEvent.click((await screen.findAllByRole('button', { name: 'Edit' }))[0]);
            slots[0].label = 'Driveway';
            let dialog = within(screen.getByRole('dialog'));
            await fireEvent.input(dialog.getByLabelText('Label'), { target: { value: 'Workshop' } });
            await fireEvent.input(dialog.getByLabelText('Password'), { target: { value: 'draft-password' } });
            await fireEvent.click(dialog.getByRole('button', { name: 'Save' }));
            await dialog.findByText(/saved label changed in another editor/);
            expect(dialog.getByLabelText('Label')).toHaveValue('Workshop');
            expect(dialog.getByLabelText('Password')).toHaveValue('draft-password');
            expect(dialog.getByRole('button', { name: 'Save' })).toBeDisabled();
            await fireEvent.click(dialog.getByRole('button', { name: 'Save' }));
            expect(jsonBodies(fetchMock, '/api/wifi/networks')).toHaveLength(1);
            await fireEvent.click(dialog.getByRole('button', { name: 'Cancel' }));
            const updated = (await screen.findByText('Driveway')).closest('.rounded-box');
            await fireEvent.click(within(updated).getByRole('button', { name: 'Edit' }));
            dialog = within(screen.getByRole('dialog'));
            expect(dialog.getByLabelText('Label')).toHaveValue('Driveway');
            expect(dialog.getByLabelText('Password')).toHaveValue('');
            await fireEvent.input(dialog.getByLabelText('Label'), { target: { value: '' } });
            await fireEvent.click(dialog.getByRole('button', { name: 'Save' }));
            await screen.findByText('Saved HomeWifi');
            expect(jsonBodies(fetchMock, '/api/wifi/networks').at(-1)).toEqual({
                index: 0, ssid: 'HomeWifi', expectedSsid: 'HomeWifi', label: '', expectedLabel: 'Driveway'
            });
            expect(slots[0].label).toBe('Saved');
        } finally { unmount(); }
    });

    it('starts subsequent typing from the acknowledged label without replaying the password', async () => {
        const slots = defaultSlots.map((slot) => ({ ...slot }));
        const firstReply = Promise.withResolvers();
        let writes = 0;
        const fetchMock = installDefaultFetch([
            { method: 'GET', match: '/api/wifi/networks', respond: () => jsonResponse({ slots }) },
            { method: 'POST', match: '/api/wifi/networks', respond: ({ init }) => {
                writes += 1;
                slots[0].label = JSON.parse(init.body).label;
                return writes === 1 ? firstReply.promise : jsonResponse({ success: true, index: 0 });
            } }
        ]);
        const { unmount } = render(Page);
        try {
            await fireEvent.click((await screen.findAllByRole('button', { name: 'Edit' }))[0]);
            const dialog = within(screen.getByRole('dialog'));
            const label = dialog.getByLabelText('Label');
            const password = dialog.getByLabelText('Password');
            const save = dialog.getByRole('button', { name: 'Save' });
            await fireEvent.input(label, { target: { value: 'First edit' } });
            await fireEvent.input(password, { target: { value: '<new-test-password>' } });
            await fireEvent.click(save);
            await waitFor(() => expect(writes).toBe(1));
            await fireEvent.input(label, { target: { value: 'Second edit' } });
            firstReply.resolve(jsonResponse({ success: true, index: 0 }));
            await waitFor(() => expect(save).toBeEnabled());
            expect(password).toHaveValue('');
            expect(label).toHaveValue('Second edit');
            await fireEvent.click(save);
            await waitFor(() => expect(screen.queryByRole('dialog')).toBeNull());
            expect(jsonBodies(fetchMock, '/api/wifi/networks').at(-1)).toEqual({
                index: 0, ssid: 'HomeWifi', expectedSsid: 'HomeWifi', label: 'Second edit', expectedLabel: 'First edit'
            });
        } finally { unmount(); }
    });

    it.each(['rename', 'password', 'competing rename', 'partial receipt'])(
        'continues a cleared-label save from the committed device default for %s', async (next) => {
        const slots = defaultSlots.map((slot) => ({ ...slot }));
        const first = Promise.withResolvers();
        let writes = 0;
        const fetchMock = installDefaultFetch([
            { method: 'GET', match: '/api/wifi/networks', respond: () => jsonResponse({ slots }) },
            { method: 'POST', match: '/api/wifi/networks', respond: ({ init }) => {
                const edit = JSON.parse(init.body);
                if (++writes === 1) {
                    slots[0].label = 'Saved';
                    return first.promise;
                }
                if (Object.hasOwn(edit, 'expectedLabel') && edit.expectedLabel !== slots[0].label) {
                    return jsonResponse({ success: false, error: 'network_label_changed' }, 409);
                }
                if (Object.hasOwn(edit, 'label')) slots[0].label = edit.label;
                return jsonResponse({ success: true, index: 0, label: slots[0].label });
            } }
        ]);
        const { unmount } = render(Page);
        try {
            await fireEvent.click((await screen.findAllByRole('button', { name: 'Edit' }))[0]);
            const dialog = within(screen.getByRole('dialog'));
            const save = dialog.getByRole('button', { name: 'Save' });
            await fireEvent.input(dialog.getByLabelText('Label'), { target: { value: '' } });
            await fireEvent.click(save);
            await waitFor(() => expect(writes).toBe(1));
            const secret = '<fixture-password>';
            const passwordEdit = next === 'password';
            await fireEvent.input(dialog.getByLabelText(passwordEdit ? 'Password' : 'Label'),
                { target: { value: passwordEdit ? secret : 'Workshop' } });
            if (next === 'competing rename') slots[0].label = 'Other editor';
            if (next === 'partial receipt') {
                first.resolve(jsonResponse({ success: true, index: 0 }));
                await dialog.findByText(/The WiFi save reply was lost or unreadable/);
                expect(save).toBeDisabled();
                expect(dialog.getByLabelText('Label')).toHaveValue('Workshop');
                expect(writes).toBe(1);
                return;
            }
            first.resolve(jsonResponse({ success: true, index: 0, label: 'Saved' }));
            await waitFor(() => expect(save).toBeEnabled());
            expect(dialog.getByLabelText('Label')).toHaveValue(passwordEdit ? 'Saved' : 'Workshop');
            await fireEvent.click(save);
            expect(jsonBodies(fetchMock, '/api/wifi/networks').at(-1)).toEqual({
                index: 0, ssid: 'HomeWifi', expectedSsid: 'HomeWifi',
                ...(passwordEdit ? { password: secret } : { label: 'Workshop', expectedLabel: 'Saved' })
            });
            if (next === 'competing rename') {
                await dialog.findByText(/The saved label changed in another editor/);
                expect(slots[0].label).toBe('Other editor');
                expect(dialog.getByLabelText('Label')).toHaveValue('Workshop');
            } else {
                await waitFor(() => expect(screen.queryByRole('dialog')).toBeNull());
                expect(slots[0].label).toBe(passwordEdit ? 'Saved' : 'Workshop');
            }
        } finally { unmount(); }
    });

    it.each(['committed', 'discarded'])('shows the actual saved label after a %s write with an unreadable reply', async (outcome) => {
        const slots = defaultSlots.map((slot) => ({ ...slot }));
        const fetchMock = installDefaultFetch([
            { method: 'GET', match: '/api/wifi/networks', respond: () => jsonResponse({ slots }) },
            { method: 'POST', match: '/api/wifi/networks', respond: ({ init }) => {
                if (outcome === 'committed') slots[0].label = JSON.parse(init.body).label;
                return new Response('{', { status: 200 });
            } }
        ]);
        const { unmount } = render(Page);
        try {
            await fireEvent.click((await screen.findAllByRole('button', { name: 'Edit' }))[0]);
            const dialog = within(screen.getByRole('dialog'));
            await fireEvent.input(dialog.getByLabelText('Label'), { target: { value: 'Outside' } });
            const save = dialog.getByRole('button', { name: 'Save' });
            await fireEvent.click(save);
            const currentLabel = outcome === 'committed' ? 'Outside' : 'Garage';
            await dialog.findByText('The device lists HomeWifi with label “' + currentLabel + '” and priority 0.');
            expect(dialog.getByLabelText('Label')).toHaveValue('Outside');
            expect(dialog.queryByText(/which password was saved/)).toBeNull();
            expect(save).toBeDisabled();
            await fireEvent.click(save);
            expect(jsonBodies(fetchMock, '/api/wifi/networks')).toHaveLength(1);
            expect(screen.queryByText('Saved HomeWifi')).toBeNull();
        } finally { unmount(); }
    });

    it.each([['manual', true], ['manual', false], ['scan', true], ['scan', false]])(
        'keeps hidden password status unknown after a lost %s save (committed %s)', async (path, committed) => {
        let devicePassword = 'previous-password';
        const fetchMock = installDefaultFetch([
            { method: 'POST', match: '/api/wifi/scan', respond: jsonResponse({
                scanning: false, networks: [{ ssid: 'HomeWifi', secure: true, rssi: -40 }]
            }) },
            { method: 'POST', match: '/api/wifi/networks', respond: ({ init }) => {
                if (committed) devicePassword = JSON.parse(init.body).password;
                throw new TypeError('disconnected');
            } }
        ]);
        const { unmount } = render(Page);
        try {
            if (path === 'manual') {
                await fireEvent.click((await screen.findAllByRole('button', { name: 'Edit' }))[0]);
            } else {
                await openScanModal();
                await fireEvent.click(await screen.findByRole('button', { name: /HomeWifi.*dBm/ }));
            }
            const dialog = within(screen.getByRole('dialog'));
            const password = dialog.getByLabelText('Password');
            await fireEvent.input(password, { target: { value: 'draft-password' } });
            const save = dialog.getByRole('button', { name: path === 'manual' ? 'Save' : 'Save Network' });
            await fireEvent.click(save);
            await dialog.findByText(/The device lists HomeWifi with label “Garage”/);
            expect(dialog.getByText('The device cannot confirm which password was saved.')).toBeInTheDocument();
            expect(password).toHaveValue('draft-password');
            expect(save).toBeDisabled();
            await fireEvent.keyDown(password, { key: 'Enter' });
            await fireEvent.click(save);
            expect(jsonBodies(fetchMock, '/api/wifi/networks')).toHaveLength(1);
            expect(devicePassword).toBe(committed ? 'draft-password' : 'previous-password');
            expect(screen.queryByText('Saved HomeWifi')).toBeNull();
            if (path === 'scan') {
                await fireEvent.click(dialog.getByRole('button', { name: 'Back' }));
                expect(dialog.getByRole('button', { name: 'Rescan' })).toBeEnabled();
                await fireEvent.click(dialog.getByRole('button', { name: /HomeWifi.*dBm/ }));
                expect(dialog.getByLabelText('Password')).toHaveValue('');
                expect(dialog.queryByText(/save reply was lost/)).toBeNull();
                expect(jsonBodies(fetchMock, '/api/wifi/networks')).toHaveLength(1);
            }
        } finally { unmount(); }
    });

    it('blocks an overlong label in the editor and accepts 32 UTF-8 bytes', async () => {
        const fetchMock = installDefaultFetch();
        const { unmount } = render(Page);
        try {
            await fireEvent.click((await screen.findAllByRole('button', { name: 'Edit' }))[0]);
            const dialog = within(screen.getByRole('dialog'));
            const label = dialog.getByLabelText('Label');
            const boundary = 'é'.repeat(16);
            const save = dialog.getByRole('button', { name: 'Save' });
            await fireEvent.input(label, { target: { value: boundary + 'a' } });
            expect(label).toHaveAccessibleDescription('The label can be at most 32 bytes.');
            expect(save).toBeDisabled();
            await fireEvent.click(save);
            expect(jsonBodies(fetchMock, '/api/wifi/networks')).toHaveLength(0);
            await fireEvent.input(label, { target: { value: boundary } });
            expect(save).toBeEnabled();
            await fireEvent.click(save);
            await screen.findByText('Saved HomeWifi');
            expect(jsonBodies(fetchMock, '/api/wifi/networks')[0].label).toBe(boundary);
        } finally { unmount(); }
    });

    it('allows a label-only edit of an existing whitespace-only SSID', async () => {
        const slots = [
            {
                index: 0,
                ssid: '   ',
                label: 'Whitespace',
                priority: 0,
                hasPassword: true,
                lastConnectedAtSec: 0,
                configured: true
            }
        ];
        const fetchMock = installDefaultFetch([], { slots });
        const { unmount } = render(Page);

        await screen.findByText('Whitespace');
        await fireEvent.click(screen.getByRole('button', { name: /^Edit$/i }));
        await screen.findByText('Edit Saved Network');
        expect(screen.getByLabelText('SSID')).toHaveValue('   ');
        await fireEvent.input(screen.getByLabelText('Label'), {
            target: { value: 'Whitespace Updated' }
        });
        const save = screen.getByRole('button', { name: /^Save$/i });
        expect(save).toBeEnabled();
        await fireEvent.click(save);

        await waitFor(() => {
            expect(jsonBodies(fetchMock, '/api/wifi/networks').at(-1)).toMatchObject({
                index: 0,
                ssid: '   ',
                expectedSsid: '   ',
                label: 'Whitespace Updated'
            });
        });

        unmount();
    });

    it('deletes a saved network slot', async () => {
        const fetchMock = installDefaultFetch();
        vi.stubGlobal(
            'confirm',
            vi.fn(() => true)
        );
        const { unmount } = render(Page);

        await screen.findByText('Garage');
        await fireEvent.click(screen.getAllByRole('button', { name: /^Delete$/i })[0]);

        await screen.findByText('Deleted HomeWifi');
        expect(jsonBodies(fetchMock, '/api/wifi/networks/delete').at(-1)).toEqual({ index: 0, expectedSsid: 'HomeWifi' });

        unmount();
    });

    it.each([
        { label: 'Delete', action: 'delete', failReadback: false },
        { label: 'Test', action: 'test', failReadback: false },
        { label: 'Test', action: 'test', failReadback: true }
    ])('refreshes a stale $label target without replaying it (readback failure $failReadback)', async ({ label, action, failReadback }) => {
        const readback = Promise.withResolvers();
        const initialSlots = defaultSlots.map((slot) => slot.index === 0 ? { ...slot, ssid: ' HomeWifi ' } : slot);
        const currentSlots = initialSlots.map((slot) => slot.index === 0
            ? { ...slot, ssid: 'ReplacementWifi', label: 'Replacement' } : slot);
        let reads = 0;
        const endpoint = `/api/wifi/networks/${action}`;
        const fetchMock = installDefaultFetch([
            { method: 'GET', match: '/api/wifi/networks', respond: () => {
                reads += 1;
                if (reads === 1) return jsonResponse({ slots: initialSlots });
                if (reads === 2) return readback.promise;
                return jsonResponse({ slots: currentSlots });
            } },
            { method: 'POST', match: endpoint, respond: jsonResponse({ error: 'network_slot_changed' }, 409) }
        ]);
        vi.stubGlobal('confirm', vi.fn(() => true));
        const { unmount } = render(Page);
        try {
            const garage = (await screen.findByText('Garage')).closest('.rounded-box');
            const actionButton = within(garage).getByRole('button', { name: label });
            await fireEvent.click(actionButton);
            await screen.findByText('Saved WiFi networks changed. Review the list before trying again.');
            expect(actionButton).toBeDisabled();
            expect(within(garage).getByRole('button', { name: 'Edit' })).toBeDisabled();
            expect(jsonBodies(fetchMock, endpoint)).toEqual([{ index: 0, expectedSsid: ' HomeWifi ' }]);
            expect(screen.queryByText(/^Testing connection to/)).not.toBeInTheDocument();
            expect(screen.queryByText(/^Deleted/)).not.toBeInTheDocument();

            if (failReadback) {
                readback.resolve(jsonResponse({ error: 'unavailable' }, 503));
                await screen.findByText('Failed to load saved WiFi networks');
                const retry = screen.getByRole('button', { name: 'Retry saved networks' });
                await waitFor(() => expect(retry).toBeEnabled());
                expect(actionButton).toBeDisabled();
                await fireEvent.click(retry);
            } else {
                readback.resolve(jsonResponse({ slots: currentSlots }));
            }
            await screen.findByText('Replacement');
            expect(screen.queryByText('Garage')).not.toBeInTheDocument();
            expect(jsonBodies(fetchMock, endpoint)).toHaveLength(1);
            expect(fetchMock.mock.calls.filter(([url, init]) =>
                url === '/api/wifi/networks' && (init?.method || 'GET') === 'GET')
                .every(([, init]) => init.cache === 'no-store')).toBe(true);
        } finally {
            readback.resolve(jsonResponse({ slots: currentSlots }));
            unmount();
        }
    });

    it.each(['success', 'HTTP error', 'transport error'])(
        'keeps both completed deletions after an older saved-network read returns %s',
        async (outcome) => {
            const oldRead = Promise.withResolvers();
            let reads = 0;
            let statusReads = 0;
            const emptySlots = defaultSlots.map((slot) => ({ ...slot, ssid: '', label: '', configured: false }));
            const fetchMock = installDefaultFetch([
                { method: 'GET', match: '/api/wifi/networks', respond: () => {
                    reads += 1;
                    if (reads === 2) return oldRead.promise;
                    return jsonResponse({ slots: reads === 1 ? defaultSlots : emptySlots });
                } },
                { method: 'GET', match: '/api/wifi/status', respond: () => {
                    statusReads += 1;
                    return jsonResponse({ enabled: true, state: 'disconnected' });
                } }
            ]);
            vi.stubGlobal('confirm', vi.fn(() => true));
            const { unmount } = render(Page);
            try {
                await screen.findByText('Garage');
                const deletes = screen.getAllByRole('button', { name: 'Delete' });
                await fireEvent.click(deletes[0]);
                await waitFor(() => expect(reads).toBe(2));
                expect(deletes[1]).toBeEnabled();
                await fireEvent.click(deletes[1]);
                await screen.findByText('Slot 2: Empty slot');
                // Status refreshes are independent of the pending list read.
                await waitFor(() => expect(statusReads).toBe(3));
                if (outcome === 'transport error') oldRead.reject(new Error('offline'));
                else oldRead.resolve(jsonResponse({ slots: [emptySlots[0], ...defaultSlots.slice(1)] }, outcome === 'HTTP error' ? 500 : 200));
                await new Promise((resolve) => setTimeout(resolve, 0));
                expect(statusReads).toBe(3);
                expect(screen.queryByText('Phone')).not.toBeInTheDocument();
                expect(screen.queryByText('Failed to load saved WiFi networks')).not.toBeInTheDocument();
                expect(jsonBodies(fetchMock, '/api/wifi/networks/delete')).toEqual([{ index: 0, expectedSsid: 'HomeWifi' }, { index: 1, expectedSsid: 'PhoneHotspot' }]);
            } finally { unmount(); }
        }
    );

    it('invalidates an old saved-network read before the next mutation finishes', async () => {
        const oldRead = Promise.withResolvers();
        const secondDelete = Promise.withResolvers();
        let reads = 0;
        let deletes = 0;
        let statusReads = 0;
        installDefaultFetch([
            { method: 'GET', match: '/api/wifi/networks', respond: () => {
                reads += 1;
                return reads === 2 ? oldRead.promise : jsonResponse({ slots: defaultSlots });
            } },
            { method: 'POST', match: '/api/wifi/networks/delete', respond: () => {
                deletes += 1;
                return deletes === 2 ? secondDelete.promise : jsonResponse({ success: true });
            } },
            { method: 'GET', match: '/api/wifi/status', respond: () => {
                statusReads += 1;
                return jsonResponse({ enabled: true, state: 'disconnected' });
            } }
        ]);
        vi.stubGlobal('confirm', vi.fn(() => true));
        const { unmount } = render(Page);
        try {
            await screen.findByText('Garage');
            const buttons = screen.getAllByRole('button', { name: 'Delete' });
            await fireEvent.click(buttons[0]);
            await waitFor(() => expect(reads).toBe(2));
            await fireEvent.click(buttons[1]);
            oldRead.resolve(jsonResponse({ slots: [] }));
            await waitFor(() => expect(statusReads).toBe(2));
            // The second operation owns the next authoritative read. An older
            // completion must not publish or unlock an editor in the meantime.
            expect(screen.getByText('Garage')).toBeInTheDocument();
            await openManualEditor();
            await fireEvent.input(screen.getByLabelText('SSID'), { target: { value: 'Independent draft' } });
            expect(screen.getByRole('button', { name: /^Save$/ })).toBeDisabled();
            secondDelete.resolve(jsonResponse({ success: false }, 500));
            await waitFor(() => expect(reads).toBe(3));
            await waitFor(() => expect(screen.getByRole('button', { name: /^Save$/ })).toBeEnabled());
            expect(screen.getByLabelText('SSID')).toHaveValue('Independent draft');
            expect(screen.getByText('Failed to delete WiFi network')).toBeInTheDocument();
        } finally { unmount(); }
    });

    it('reconciles an earlier-started deletion that commits after a newer deletion', async () => {
        const firstDelete = Promise.withResolvers();
        let reads = 0;
        let deletes = 0;
        const emptySlots = defaultSlots.map((slot) => ({ ...slot, ssid: '', label: '', configured: false }));
        installDefaultFetch([
            { method: 'POST', match: '/api/wifi/networks/delete', respond: () => {
                deletes += 1;
                return deletes === 1 ? firstDelete.promise : jsonResponse({ success: true });
            } },
            { method: 'GET', match: '/api/wifi/networks', respond: () => {
                reads += 1;
                const slots = reads === 1 ? defaultSlots : reads === 2 ? [defaultSlots[0], ...emptySlots.slice(1)] : emptySlots;
                return jsonResponse({ slots });
            } }
        ]);
        vi.stubGlobal('confirm', vi.fn(() => true));
        const { unmount } = render(Page);
        try {
            await screen.findByText('Garage');
            const deletes = screen.getAllByRole('button', { name: 'Delete' });
            await fireEvent.click(deletes[0]);
            await fireEvent.click(deletes[1]);
            await screen.findByText('Slot 2: Empty slot');
            expect(screen.getByText('Garage')).toBeInTheDocument();
            firstDelete.resolve(jsonResponse({ success: true }));
            await screen.findByText('Slot 1: Empty slot');
            expect(screen.queryByText('Garage')).not.toBeInTheDocument();
            expect(screen.queryByText('Phone')).not.toBeInTheDocument();
        } finally { unmount(); }
    });

    it('keeps the latest saved-network read error when an older success arrives, then recovers', async () => {
        const oldRead = Promise.withResolvers();
        let reads = 0;
        let statusReads = 0;
        const emptySlots = defaultSlots.map((slot) => ({ ...slot, ssid: '', label: '', configured: false }));
        installDefaultFetch([
            { method: 'GET', match: '/api/wifi/networks', respond: () => {
                reads += 1;
                if (reads === 2) return oldRead.promise;
                if (reads === 3) return jsonResponse({}, 500);
                return jsonResponse({ slots: reads === 1 ? defaultSlots : emptySlots });
            } },
            { method: 'GET', match: '/api/wifi/status', respond: () => {
                statusReads += 1;
                return jsonResponse({ enabled: true, state: 'disconnected' });
            } }
        ]);
        vi.stubGlobal('confirm', vi.fn(() => true));
        const { unmount } = render(Page);
        try {
            await screen.findByText('Garage');
            const deletes = screen.getAllByRole('button', { name: 'Delete' });
            await fireEvent.click(deletes[0]);
            await waitFor(() => expect(reads).toBe(2));
            await fireEvent.click(deletes[1]);
            await screen.findByText('Failed to load saved WiFi networks');
            await waitFor(() => expect(statusReads).toBe(3));
            oldRead.resolve(jsonResponse({ slots: [] }));
            await new Promise((resolve) => setTimeout(resolve, 0));
            expect(statusReads).toBe(3);
            expect(screen.getByText('Failed to load saved WiFi networks')).toBeInTheDocument();
            expect(screen.getByText('Garage')).toBeInTheDocument();
            // Read-only retry reconciles both committed deletions.
            expect(wifiClientToggle()).toBeDisabled();
            const retry = screen.getByRole('button', { name: 'Retry saved networks' });
            await waitFor(() => expect(retry).toBeEnabled());
            await fireEvent.click(retry);
            await screen.findByText('Slot 1: Empty slot');
            expect(screen.queryByText('Failed to load saved WiFi networks')).not.toBeInTheDocument();
        } finally { unmount(); }
    });

    it.each(['manual save', 'scan save', 'reorder', 'toggle'])(
        'protects the saved-network refresh from %s against a stale sibling read',
        async (operation) => {
            const oldRead = Promise.withResolvers();
            let reads = 0;
            let statusReads = 0;
            const initialIsOrder = operation === 'manual save';
            const slots = operation === 'reorder' ? defaultSlots.map((slot) => slot.index === 2
                ? { ...slot, ssid: 'ThirdWifi', label: 'Third network', configured: true }
                : slot) : defaultSlots;
            installDefaultFetch([
                { method: 'GET', match: '/api/wifi/networks', respond: () => {
                    reads += 1;
                    return reads === 2 ? oldRead.promise : jsonResponse({ slots });
                } },
                { method: 'GET', match: '/api/wifi/status', respond: () => {
                    statusReads += 1;
                    return jsonResponse({ enabled: true, state: 'disconnected' });
                } },
                { method: 'POST', match: '/api/wifi/scan', respond: jsonResponse({ scanning: false, networks: [{ ssid: 'Open network', secure: false, rssi: -30 }] }) },
                { method: 'POST', match: '/api/settings/restore', respond: jsonResponse({ success: true }) }
            ]);
            vi.stubGlobal('confirm', vi.fn(() => true));
            const { unmount } = render(Page);
            try {
                await screen.findByText('Garage');
                const deleteRow = operation === 'reorder'
                    ? (await screen.findByText('Third network')).closest('.rounded-box') : document.body;
                await fireEvent.click(initialIsOrder ? screen.getByRole('button', { name: 'Move PhoneHotspot up' })
                    : within(deleteRow).getAllByRole('button', { name: 'Delete' })[0]);
                await waitFor(() => expect(reads).toBe(2));
                await performSavedWifiOperation(operation);
                await waitFor(() => expect(reads).toBe(3));
                // Wait until the latest response has published before the old
                // response reports a failure. Both callbacks enter real UI code.
                await waitFor(() => expect(screen.getByText('Saved Networks').parentElement.querySelector('.loading')).toBeNull());
                const expectedStatusReads = statusReads;
                oldRead.resolve(jsonResponse({}, 500));
                if (initialIsOrder) {
                    await waitFor(() => expect(screen.getByRole('button', { name: 'Move PhoneHotspot up' })).toBeEnabled());
                } else {
                    await new Promise((resolve) => setTimeout(resolve, 0));
                    expect(statusReads).toBe(expectedStatusReads);
                }
                expect(screen.queryByText('Failed to load saved WiFi networks')).not.toBeInTheDocument();
                expect(screen.getByText('Garage')).toBeInTheDocument();
            } finally { unmount(); }
        }
    );

    it.each(['HTTP error', 'transport error'])(
        'reconciles saved networks after an ambiguous deletion %s',
        async (outcome) => {
            let reads = 0;
            installDefaultFetch([
                { method: 'GET', match: '/api/wifi/networks', respond: () => {
                    reads += 1;
                    return jsonResponse({ slots: reads === 1 ? defaultSlots : [] });
                } },
                { method: 'POST', match: '/api/wifi/networks/delete', respond: () => {
                    if (outcome === 'transport error') throw new Error('reply lost');
                    return jsonResponse({}, 500);
                } }
            ]);
            vi.stubGlobal('confirm', vi.fn(() => true));
            const { unmount } = render(Page);
            try {
                await screen.findByText('Garage');
                await fireEvent.click(screen.getAllByRole('button', { name: 'Delete' })[0]);
                await screen.findByText('No saved WiFi networks yet. Add a car hotspot, phone hotspot, or garage AP so future maintenance sessions can auto-join.');
                expect(screen.getByText('Failed to delete WiFi network')).toBeInTheDocument();
                expect(screen.queryByText('Garage')).not.toBeInTheDocument();
                expect(reads).toBe(2);
            } finally { unmount(); }
        }
    );

    it.each(['acknowledged reply', 'lost reply'])(
        'requires saved-network readback before replacing an apparently empty slot after %s',
        async (outcome) => {
            let reads = 0;
            let slots = defaultSlots;
            let allowReadback = false;
            const fetchMock = installDefaultFetch([
                { method: 'GET', match: '/api/wifi/networks', respond: () => {
                    reads += 1;
                    return reads === 1 || allowReadback ? jsonResponse({ slots }) : jsonResponse({}, 503);
                } },
                { method: 'POST', match: '/api/wifi/networks', respond: ({ init }) => {
                    const { index, ssid, password, priority } = JSON.parse(init.body);
                    slots = slots.map((slot) => slot.index === index
                        ? { ...slot, ssid, label: ssid, configured: true, hasPassword: Boolean(password),
                            priority: priority ?? slot.priority }
                        : slot);
                    if (outcome === 'lost reply') throw new Error('reply lost after commit');
                    return jsonResponse({ success: true, index });
                } }
            ]);
            const { unmount } = render(Page);
            try {
                const slot = (await screen.findByText('Slot 3: Empty slot')).closest('.rounded-box');
                const open = within(slot).getByRole('button', { name: 'Enter manually' });
                await fireEvent.click(open);
                await fireEvent.input(screen.getByLabelText('SSID'), { target: { value: 'First network' } });
                await fireEvent.input(screen.getByLabelText('Password'), { target: { value: 'placeholder' } });
                await fireEvent.click(screen.getByRole('button', { name: /^Save$/ }));
                await screen.findByText('Failed to load saved WiFi networks');
                const cancel = screen.queryByRole('button', { name: 'Cancel' });
                if (cancel) {
                    await waitFor(() => expect(cancel).toBeEnabled());
                    await fireEvent.click(cancel);
                }

                if (!open.matches(':disabled')) {
                    await fireEvent.click(open);
                    await fireEvent.input(screen.getByLabelText('SSID'), { target: { value: 'Replacement network' } });
                    await fireEvent.click(screen.getByRole('button', { name: /^Save$/ }));
                }
                expect(jsonBodies(fetchMock, '/api/wifi/networks')).toEqual([
                    expect.objectContaining({ index: 2, ssid: 'First network', password: 'placeholder' })
                ]);
                expect(open).toBeDisabled();
                const retry = screen.getByRole('button', { name: 'Retry saved networks' });
                await waitFor(() => expect(retry).toBeEnabled());
                allowReadback = true;
                await fireEvent.click(retry);
                await screen.findByText('SSID: First network');
                expect(screen.queryByText('Slot 3: Empty slot')).not.toBeInTheDocument();
                expect(jsonBodies(fetchMock, '/api/wifi/networks')).toHaveLength(1);
            } finally { unmount(); }
        }
    );

    it('keeps a changed slot protected when its catalog read is superseded by another slot write', async () => {
        const firstRead = Promise.withResolvers();
        const otherWrite = Promise.withResolvers();
        const updatedSlots = defaultSlots.map((slot) => slot.index === 2
            ? { ...slot, ssid: 'First network', configured: true, hasPassword: true }
            : slot);
        let reads = 0;
        const fetchMock = installDefaultFetch([
            { method: 'GET', match: '/api/wifi/networks', respond: () => {
                reads += 1;
                if (reads === 2) return firstRead.promise;
                return jsonResponse({ slots: reads === 1 ? defaultSlots : updatedSlots });
            } },
            { method: 'POST', match: '/api/wifi/networks/delete', respond: () => otherWrite.promise }
        ]);
        vi.stubGlobal('confirm', vi.fn(() => true));
        const { unmount } = render(Page);
        try {
            const slot = (await screen.findByText('Slot 3: Empty slot')).closest('.rounded-box');
            const open = within(slot).getByRole('button', { name: 'Enter manually' });
            const scan = within(slot).getByRole('button', { name: 'Pick from scan' });
            await fireEvent.click(open);
            await fireEvent.input(screen.getByLabelText('SSID'), { target: { value: 'First network' } });
            await fireEvent.click(screen.getByRole('button', { name: /^Save$/ }));
            await waitFor(() => expect(reads).toBe(2));
            expect(open).toBeDisabled();
            expect(scan).toBeDisabled();
            const deleteButton = within(screen.getByText('Garage').closest('.rounded-box'))
                .getByRole('button', { name: 'Delete' });
            expect(deleteButton).toBeEnabled();
            await fireEvent.click(deleteButton);
            expect(screen.getByRole('button', { name: 'Move PhoneHotspot up' })).toBeDisabled();
            firstRead.resolve(jsonResponse({ slots: updatedSlots }));
            await new Promise((resolve) => setTimeout(resolve, 0));
            expect(screen.getByText('Slot 3: Empty slot')).toBeInTheDocument();
            expect(open).toBeDisabled();
            expect(scan).toBeDisabled();
            await fireEvent.click(scan);
            expect(jsonBodies(fetchMock, '/api/wifi/scan')).toEqual([]);

            otherWrite.resolve(jsonResponse({ success: true }));
            const saved = (await screen.findByText('SSID: First network')).closest('.rounded-box');
            await waitFor(() => expect(within(saved).getByRole('button', { name: 'Edit' })).toBeEnabled());
            expect(jsonBodies(fetchMock, '/api/wifi/networks')).toHaveLength(1);
            expect(jsonBodies(fetchMock, '/api/wifi/networks/delete')).toEqual([{ index: 0, expectedSsid: 'HomeWifi' }]);
        } finally {
            firstRead.resolve(jsonResponse({ slots: updatedSlots }));
            otherWrite.resolve(jsonResponse({ success: true }));
            unmount();
        }
    });

    it('retries a lost scan save readback from the retained draft before offering current Edit', async () => {
        let allowReadback = false;
        let slots = defaultSlots;
        let writes = 0;
        const fetchMock = installDefaultFetch([
            { method: 'POST', match: '/api/wifi/scan', respond: jsonResponse({
                scanning: false, networks: [{ ssid: 'Scanned network', secure: true, rssi: -30 }]
            }) },
            { method: 'GET', match: '/api/wifi/networks', respond: () =>
                writes === 0 || allowReadback ? jsonResponse({ slots }) : jsonResponse({}, 503) },
            { method: 'POST', match: '/api/wifi/networks', respond: ({ init }) => {
                writes += 1;
                const { index, ssid, password, label, priority } = JSON.parse(init.body);
                slots = slots.map((slot) => slot.index === index
                    ? { ...slot, ssid, label: label || ssid, configured: true,
                        hasPassword: password === undefined ? slot.hasPassword : Boolean(password), priority: priority ?? slot.priority }
                    : slot);
                if (writes === 1) throw new Error('reply lost after commit');
                return jsonResponse({ success: true, index });
            } }
        ]);
        const { unmount } = render(Page);
        try {
            const slot = (await screen.findByText('Slot 3: Empty slot')).closest('.rounded-box');
            await fireEvent.click(within(slot).getByRole('button', { name: 'Pick from scan' }));
            const picker = await screen.findByRole('dialog', { name: 'Pick WiFi Network to Save' });
            await fireEvent.click(await within(picker).findByRole('button', { name: /Scanned network/ }));
            const password = within(picker).getByLabelText('Password');
            await fireEvent.input(password, { target: { value: 'changeme' } });
            const save = within(picker).getByRole('button', { name: 'Save Network' });
            await fireEvent.click(save);
            const retry = await within(picker).findByRole('button', { name: 'Retry saved networks' });
            expect(save).toBeDisabled();
            expect(password).toHaveValue('changeme');
            await waitFor(() => expect(retry).toBeEnabled());
            allowReadback = true;
            await fireEvent.click(retry);
            await within(picker).findByText(/This saved network slot changed/);
            await fireEvent.keyDown(password, { key: 'Enter' });
            expect(save).toBeDisabled();
            expect(writes).toBe(1);
            await fireEvent.click(within(picker).getByRole('button', { name: 'Close' }));

            const saved = screen.getByText('SSID: Scanned network').closest('.rounded-box');
            await fireEvent.click(within(saved).getByRole('button', { name: 'Edit' }));
            await fireEvent.input(screen.getByLabelText('Label'), { target: { value: 'Travel WiFi' } });
            await fireEvent.click(screen.getByRole('button', { name: /^Save$/ }));
            await screen.findByText('Travel WiFi');
            expect(jsonBodies(fetchMock, '/api/wifi/networks')).toEqual([
                { index: 2, expectedSsid: '', ssid: 'Scanned network', password: 'changeme' },
                { index: 2, expectedSsid: 'Scanned network', ssid: 'Scanned network', label: 'Travel WiFi', expectedLabel: 'Scanned network' }
            ]);
        } finally { unmount(); }
    });

    it('reconciles saved slots even when a later Test supersedes toggle status', async () => {
        const oldCatalog = Promise.withResolvers();
        const toggleStatus = Promise.withResolvers();
        const updatedSlots = defaultSlots.map((slot) => slot.index === 2
            ? { ...slot, ssid: 'First network', configured: true }
            : slot);
        let catalogs = 0;
        let statuses = 0;
        const fetchMock = installDefaultFetch([
            { method: 'GET', match: '/api/wifi/networks', respond: () => {
                catalogs += 1;
                return catalogs === 2 ? oldCatalog.promise : jsonResponse({ slots: catalogs === 1 ? defaultSlots : updatedSlots });
            } },
            { method: 'GET', match: '/api/wifi/status', respond: () => {
                statuses += 1;
                if (statuses === 3) return toggleStatus.promise;
                return jsonResponse(statuses === 4
                    ? { enabled: true, state: 'connected', connectedSSID: 'PhoneHotspot', connectedSlotIndex: 1 }
                    : { enabled: true, state: 'disconnected' });
            } }
        ]);
        const { unmount } = render(Page);
        try {
            const slot = (await screen.findByText('Slot 3: Empty slot')).closest('.rounded-box');
            await fireEvent.click(within(slot).getByRole('button', { name: 'Enter manually' }));
            await fireEvent.input(screen.getByLabelText('SSID'), { target: { value: 'First network' } });
            await fireEvent.click(screen.getByRole('button', { name: /^Save$/ }));
            await waitFor(() => expect(catalogs).toBe(2));
            await fireEvent.click(wifiClientToggle());
            await waitFor(() => expect(statuses).toBe(3));
            const test = within(screen.getByText('Phone').closest('.rounded-box')).getByRole('button', { name: 'Test' });
            await fireEvent.click(test);
            await screen.findByText('Testing connection to PhoneHotspot...');
            oldCatalog.resolve(jsonResponse({ slots: updatedSlots }));
            toggleStatus.resolve(jsonResponse({ enabled: false, state: 'disabled' }));
            await screen.findByText('Connected to PhoneHotspot');
            await screen.findByText('SSID: First network');
            expect(catalogs).toBe(3);
            expect(jsonBodies(fetchMock, '/api/wifi/networks')).toHaveLength(1);
            expect(screen.queryByText('WiFi client disabled')).not.toBeInTheDocument();
        } finally {
            oldCatalog.resolve(jsonResponse({ slots: updatedSlots }));
            toggleStatus.resolve(jsonResponse({ enabled: false, state: 'disabled' }));
            unmount();
        }
    });

    it('keeps restore blocked after a scan save closes while catalog readback is pending', async () => {
        const catalog = Promise.withResolvers();
        let reads = 0;
        const fetchMock = installDefaultFetch([
            { method: 'GET', match: '/api/wifi/networks', respond: () =>
                ++reads === 2 ? catalog.promise : jsonResponse({ slots: defaultSlots }) },
            { method: 'POST', match: '/api/wifi/scan', respond: jsonResponse({
                scanning: false, networks: [{ ssid: 'Open network', secure: false, rssi: -30 }]
            }) },
            { method: 'POST', match: '/api/settings/restore', respond: jsonResponse({ success: true }) }
        ]);
        vi.stubGlobal('confirm', vi.fn(() => true));
        const { unmount } = render(Page);
        try {
            await screen.findByText('Garage');
            await selectRestoreFile(JSON.stringify({ _type: 'v1simple_backup', _version: 1 }));
            await performSavedWifiOperation('scan save');
            await waitFor(() => expect(reads).toBe(2));
            expect(screen.queryByRole('dialog', { name: 'Pick WiFi Network to Save' })).not.toBeInTheDocument();
            const restore = screen.getByRole('button', { name: /restore from backup/i });
            expect(restore).toBeDisabled();
            await fireEvent.click(restore);
            expect(fetchMock.mock.calls.some(([url]) => url === '/api/settings/restore')).toBe(false);
            catalog.resolve(jsonResponse({ slots: defaultSlots }));
            await waitFor(() => expect(restore).toBeEnabled());
        } finally {
            catalog.resolve(jsonResponse({ slots: defaultSlots }));
            unmount();
        }
    });

    it('keeps a manual save newer than the initial saved-network load', async () => {
        const initialRead = Promise.withResolvers();
        let reads = 0;
        const fetchMock = installDefaultFetch([
            { method: 'GET', match: '/api/wifi/networks', respond: () => {
                reads += 1;
                return reads === 1 ? initialRead.promise : jsonResponse({ slots: [{ ...defaultSlots[0], label: 'New network' }] });
            } }
        ]);
        const { unmount } = render(Page);
        try {
            await openManualEditor();
            await waitFor(() => expect(reads).toBe(1));
            await fireEvent.input(screen.getByLabelText('SSID'), { target: { value: 'New network' } });
            await fireEvent.click(screen.getByRole('button', { name: /^Save$/ }));
            await screen.findByText('New network');
            initialRead.resolve(jsonResponse({ slots: defaultSlots }));
            // Drain the older fetch body and Svelte update without triggering a
            // third request that could hide a stale publication.
            await new Promise((resolve) => setTimeout(resolve, 0));
            expect(screen.getByText('New network')).toBeInTheDocument();
            expect(screen.queryByText('Garage')).not.toBeInTheDocument();
            expect(jsonBodies(fetchMock, '/api/wifi/networks')).toHaveLength(1);
            expect(reads).toBe(2);
        } finally { unmount(); }
    });

    it.each(['manual save', 'scan save', 'reorder', 'restore', 'toggle'])(
        'keeps a failed latest saved-network read visible after %s succeeds',
        async (operation) => {
            let reads = 0;
            installDefaultFetch([
                { method: 'GET', match: '/api/wifi/networks', respond: () => {
                    reads += 1;
                    return jsonResponse({ slots: defaultSlots }, reads === 1 ? 200 : 500);
                } },
                { method: 'POST', match: '/api/wifi/scan', respond: jsonResponse({ scanning: false, networks: [{ ssid: 'Open network', secure: false, rssi: -30 }] }) },
                { method: 'POST', match: '/api/settings/restore', respond: jsonResponse({ success: true }) }
            ]);
            vi.stubGlobal('confirm', vi.fn(() => true));
            const { unmount } = render(Page);
            try {
                await screen.findByText('Garage');
                await performSavedWifiOperation(operation);
                await screen.findByText('Failed to load saved WiFi networks');
                // Include the caller's continuation after its awaited refresh.
                await new Promise((resolve) => setTimeout(resolve, 0));
                expect(screen.getByText('Failed to load saved WiFi networks')).toBeInTheDocument();
                expect(reads).toBe(2);
            } finally { unmount(); }
        }
    );

    it.each([
        ['manual save', 'HTTP error'], ['manual save', 'transport error'],
        ['scan save', 'HTTP error'], ['scan save', 'transport error'],
        ['restore', 'HTTP error'], ['restore', 'transport error']
    ])('reconciles after %s has an ambiguous %s without discarding its draft', async (operation, outcome) => {
        let reads = 0;
        installDefaultFetch([
            { method: 'GET', match: '/api/wifi/networks', respond: () => {
                reads += 1;
                return jsonResponse({ slots: reads === 1 ? defaultSlots : [{ ...defaultSlots[0], label: 'Reconciled network' }] });
            } },
            { method: 'POST', match: '/api/wifi/scan', respond: jsonResponse({ scanning: false, networks: [{ ssid: 'Open network', secure: false, rssi: -30 }] }) },
            { method: 'POST', match: (url) => ['/api/wifi/networks', '/api/settings/restore'].includes(url), respond: () => {
                if (outcome === 'transport error') throw new Error('reply lost');
                return jsonResponse({ success: false }, 500);
            } }
        ]);
        vi.stubGlobal('confirm', vi.fn(() => true));
        const { unmount } = render(Page);
        try {
            await screen.findByText('Garage');
            await performSavedWifiOperation(operation);
            await screen.findByText('Reconciled network');
            expect(reads).toBe(2);
            if (operation === 'manual save') {
                expect(screen.getByLabelText('SSID')).toHaveValue('New network');
                await waitFor(() => expect(screen.getByRole('button', { name: /^Save$/ }).disabled).toBe(outcome === 'transport error'));
            } else if (operation === 'scan save') {
                await waitFor(() => expect(screen.getByRole('button', { name: /^Save Network$/ }).disabled).toBe(outcome === 'transport error'));
            } else {
                await waitFor(() => expect(screen.getByRole('button', { name: /restore from backup/i })).toBeEnabled());
            }
            expect(screen.queryByText('Settings restored and reloaded.')).not.toBeInTheDocument();
        } finally { unmount(); }
    });

    it.each(['read', 'mutation'])(
        'does not continue saved-network work after navigation during a pending %s',
        async (pending) => {
            const response = Promise.withResolvers();
            let reads = 0;
            const fetchMock = installDefaultFetch([
                { method: 'GET', match: '/api/wifi/networks', respond: () => {
                    reads += 1;
                    return pending === 'read' && reads === 2 ? response.promise : jsonResponse({ slots: defaultSlots });
                } },
                { method: 'POST', match: '/api/wifi/networks/delete', respond: () => pending === 'mutation' ? response.promise : jsonResponse({ success: true }) }
            ]);
            vi.stubGlobal('confirm', vi.fn(() => true));
            const { unmount } = render(Page);
            await screen.findByText('Garage');
            await fireEvent.click(screen.getAllByRole('button', { name: 'Delete' })[0]);
            if (pending === 'read') await waitFor(() => expect(reads).toBe(2));
            unmount();
            const calls = fetchMock.mock.calls.length;
            response.resolve(jsonResponse({ slots: [], success: true }));
            await new Promise((resolve) => setTimeout(resolve, 0));
            expect(fetchMock.mock.calls).toHaveLength(calls);
            expect(document.body).not.toHaveTextContent('Deleted HomeWifi');
        }
    );

    it.each(['manual save', 'scan save'])(
        'refreshes connection status when %s changes the active saved network',
        async (operation) => {
            const { fetchMock, state } = installWifiStatusMutationFetch(operation);
            const { unmount } = render(Page);
            try {
                await screen.findByText(/Connected to HomeWifi • Slot 1/);
                await performWifiStatusMutation(operation);
                await expectReconciledWifiStatus(operation);
                expect(state.statusReads).toBe(2);
                const body = jsonBodies(fetchMock, '/api/wifi/networks').at(-1);
                expect(body).toMatchObject(operation === 'manual save'
                    ? { index: 0, ssid: 'ReplacementWifi' }
                    : { ssid: 'HomeWifi', password: 'placeholder' });
            } finally { unmount(); }
        }
    );

    it.each(wifiStatusMutationPaths.flatMap((operation) =>
        ['success', 'HTTP error', 'transport error'].map((outcome) => [operation, outcome])
    ))('reconciles %s after %s without reusing a pre-mutation status', async (operation, outcome) => {
        if (operation === 'restore') vi.useFakeTimers();
        const { oldStatus, state } = installWifiStatusMutationFetch(operation, { pendingStatus: true, outcome });
        const { unmount } = render(Page);
        try {
            await screen.findByText(/Connected to HomeWifi • Slot 1/);
            if (operation === 'restore') {
                // A background read can overlap restore; an active Test now
                // blocks it because Test itself addresses a saved slot index.
                await vi.advanceTimersByTimeAsync(3000);
            } else await fireEvent.click(screen.getAllByRole('button', { name: 'Test' })[0]);
            await waitFor(() => expect(state.statusReads).toBe(2));
            await performWifiStatusMutation(operation);
            await waitFor(() => expect(state.committed).toBe(true));
            oldStatus.resolve(jsonResponse(connectedWifiStatus));
            await expectReconciledWifiStatus(operation);
            expect(state.statusReads).toBe(3);
            // The Test consumer must not claim success from the obsolete reply.
            expect(screen.queryByText('Connected to HomeWifi')).not.toBeInTheDocument();
            if (outcome !== 'success') {
                const failureText = operation.includes('save')
                    ? (outcome === 'transport error' ? 'The WiFi save reply was lost or unreadable.' : 'Failed to save WiFi network')
                    : operation === 'delete' ? 'Failed to delete WiFi network'
                    : operation === 'disconnect' ? 'Failed to disconnect'
                    : outcome === 'transport error'
                        ? 'Restore response was lost or unreadable. Check the current settings before continuing.'
                        : 'Failed to restore backup';
                expect(screen.getByText(failureText)).toBeInTheDocument();
                if (operation === 'manual save') {
                    expect(screen.getByLabelText('SSID')).toHaveValue('ReplacementWifi');
                    await waitFor(() => expect(screen.getByRole('button', { name: /^Save$/ }).disabled).toBe(outcome === 'transport error'));
                } else if (operation === 'scan save') {
                    expect(screen.getByLabelText('Password')).toHaveValue('placeholder');
                    await waitFor(() => expect(screen.getByRole('button', { name: /^Save Network$/ }).disabled).toBe(outcome === 'transport error'));
                }
            }
        } finally { unmount(); }
    });

    it.each(wifiStatusMutationPaths.filter((operation) => operation !== 'restore'))(
        'reads status after Test when %s has an older status request pending',
        async (operation) => {
            const testStatus = Promise.withResolvers();
            const { fetchMock, oldStatus, state } = installWifiStatusMutationFetch(operation, {
                pendingStatus: true
            });
            // Keep the existing mutation fixtures, but make the later Test own
            // the next status request after the held pre-Test response settles.
            const defaultFetch = fetchMock.getMockImplementation();
            let testStarted = false;
            fetchMock.mockImplementation((url, init) => {
                if (url === '/api/wifi/networks/test' && init?.method === 'POST') {
                    testStarted = true;
                    return Promise.resolve(jsonResponse({ success: true }));
                }
                if (url === '/api/wifi/status' && testStarted) {
                    state.statusReads += 1;
                    return testStatus.promise;
                }
                return defaultFetch(url, init);
            });
            const { unmount } = render(Page);
            try {
                await screen.findByText(/Connected to HomeWifi • Slot 1/);
                await performWifiStatusMutation(operation);
                await waitFor(() => expect(state.statusReads).toBe(2));
                const phone = screen.getByText('Phone').closest('.rounded-box');
                const testButton = [...phone.querySelectorAll('button')]
                    .find((button) => button.textContent.trim() === 'Test');
                expect(testButton).toBeEnabled();
                await fireEvent.click(testButton);
                await screen.findByText('Testing connection to PhoneHotspot...');
                expect(jsonBodies(fetchMock, '/api/wifi/networks/test')).toEqual([{ index: 1, expectedSsid: 'PhoneHotspot' }]);
                expect(state.statusReads).toBe(2);

                oldStatus.resolve(jsonResponse({
                    enabled: operation !== 'restore',
                    state: operation === 'restore' ? 'disabled' : 'disconnected'
                }));
                await waitFor(() => expect(state.statusReads).toBe(3));
                expect(screen.queryByText('Could not connect to PhoneHotspot')).not.toBeInTheDocument();
                expect(screen.getAllByRole('button', { name: 'Test' }).every((button) => button.disabled)).toBe(true);
                testStatus.resolve(jsonResponse({
                    enabled: true,
                    state: 'connected',
                    connectedSSID: 'PhoneHotspot',
                    connectedSlotIndex: 1
                }));
                await screen.findByText('Connected to PhoneHotspot');
                expect(wifiClientToggle()).toBeChecked();
                expect(screen.getAllByRole('button', { name: 'Test' }).every((button) => !button.disabled)).toBe(true);
                expect(state.statusReads).toBe(3);
            } finally {
                oldStatus.resolve(jsonResponse({ enabled: true, state: 'disconnected' }));
                testStatus.resolve(jsonResponse({ enabled: true, state: 'disconnected' }));
                unmount();
            }
        }
    );

    it.each(wifiStatusMutationPaths.filter((operation) => operation !== 'restore'))(
        'finishes Test from current status when %s supersedes its pending reply',
        async (operation) => {
            vi.useFakeTimers();
            const { oldStatus, state } = installWifiStatusMutationFetch(operation, { pendingStatus: true });
            const { unmount } = render(Page);
            try {
                await screen.findByText(/Connected to HomeWifi • Slot 1/);
                await fireEvent.click(screen.getAllByRole('button', { name: 'Test' })[0]);
                await waitFor(() => expect(state.statusReads).toBe(2));
                await performWifiStatusMutation(operation);
                await waitFor(() => expect(state.committed).toBe(true));
                oldStatus.resolve(jsonResponse({
                    enabled: true,
                    state: 'connected',
                    connectedSSID: 'HomeWifi',
                    connectedSlotIndex: 0
                }));
                await expectReconciledWifiStatus(operation);
                expect(screen.queryByText('Connected to HomeWifi')).not.toBeInTheDocument();
                await vi.advanceTimersByTimeAsync(1000);
                await screen.findByText('Could not connect to HomeWifi');
                expect(screen.getAllByRole('button', { name: 'Test' }).every((button) => !button.disabled)).toBe(true);
                expect(state.statusReads).toBe(4);
            } finally { unmount(); }
        }
    );

    it('does not report the original network connected when its tested slot is replaced', async () => {
        vi.useFakeTimers();
        const testRequest = Promise.withResolvers();
        let savedSsid = 'HomeWifi';
        let testedSsid = null;
        let testStatusReads = 0;
        const fetchMock = installDefaultFetch([
            { method: 'POST', match: '/api/wifi/networks/test', respond: () => testRequest.promise },
            { method: 'POST', match: '/api/wifi/networks', respond: ({ init }) => {
                savedSsid = JSON.parse(init.body).ssid;
                return jsonResponse({ success: true, index: 0 });
            } },
            { method: 'GET', match: '/api/wifi/networks', respond: () => jsonResponse({
                    slots: defaultSlots.map((slot) => slot.index === 0
                        ? { ...slot, ssid: savedSsid }
                        : slot)
            }) },
            { method: 'GET', match: '/api/wifi/status', respond: () => {
                if (!testedSsid) return jsonResponse({ enabled: true, state: 'disconnected' });
                testStatusReads += 1;
                return jsonResponse(testStatusReads === 1
                    ? { enabled: true, state: 'connecting', savedSSID: 'PrimaryNetwork', pendingSSID: testedSsid, pendingSlotIndex: 0 }
                    : { enabled: true, state: 'connected', connectedSSID: testedSsid, connectedSlotIndex: 0 });
            } }
        ]);
        const { unmount } = render(Page);
        try {
            await screen.findByText('Garage');
            await fireEvent.click(screen.getAllByRole('button', { name: 'Test' })[0]);
            await waitFor(() => expect(jsonBodies(fetchMock, '/api/wifi/networks/test'))
                .toEqual([{ index: 0, expectedSsid: 'HomeWifi' }]));
            expect(screen.getAllByRole('button', { name: 'Test' })[0]).toBeDisabled();

            // The device accepts Test before the save, but the replacement
            // happens before the delayed Test acknowledgment reaches the UI.
            await performWifiStatusMutation('manual save');
            await screen.findByText('Saved ReplacementWifi');
            expect(jsonBodies(fetchMock, '/api/wifi/networks')).toEqual([
                expect.objectContaining({ index: 0, ssid: 'ReplacementWifi' })
            ]);
            testedSsid = savedSsid;
            testRequest.resolve(jsonResponse({ success: true, index: 0 }));
            await screen.findByText('Testing connection to HomeWifi...');
            await screen.findByText('Connecting to ReplacementWifi...');
            await vi.advanceTimersByTimeAsync(1000);

            expect(screen.getByText(/Connected to ReplacementWifi • Slot 1/)).toBeInTheDocument();
            expect(screen.queryByText('Connected to HomeWifi')).not.toBeInTheDocument();
            expect(screen.getByText(
                'Connection test reached ReplacementWifi, not HomeWifi'
            )).toBeInTheDocument();
            expect(screen.getAllByRole('button', { name: 'Test' })
                .every((button) => !button.disabled)).toBe(true);
        } finally { unmount(); }
    });

    it('keeps Test polling when a different saved slot is deleted', async () => {
        vi.useFakeTimers();
        const { fetchMock, oldStatus, state } = installWifiStatusMutationFetch('delete', { pendingStatus: true });
        const defaultFetch = fetchMock.getMockImplementation();
        fetchMock.mockImplementation((url, init) => {
            if (url === '/api/wifi/status' && state.committed) {
                state.statusReads += 1;
                return Promise.resolve(jsonResponse(state.statusReads === 3
                    ? { enabled: true, state: 'connecting', savedSSID: 'HomeWifi', pendingSSID: 'PhoneHotspot', pendingSlotIndex: 1 }
                    : { enabled: true, state: 'connected', connectedSSID: 'PhoneHotspot', connectedSlotIndex: 1 }));
            }
            return defaultFetch(url, init);
        });
        const { unmount } = render(Page);
        try {
            await screen.findByText(/Connected to HomeWifi • Slot 1/);
            await fireEvent.click(screen.getAllByRole('button', { name: 'Test' })[1]);
            await waitFor(() => expect(state.statusReads).toBe(2));
            await performWifiStatusMutation('delete');
            await waitFor(() => expect(state.committed).toBe(true));
            oldStatus.resolve(jsonResponse({ enabled: true, state: 'failed' }));
            await screen.findByText(/Connecting to PhoneHotspot/);
            expect(screen.queryByText('Could not connect to PhoneHotspot')).not.toBeInTheDocument();
            await vi.advanceTimersByTimeAsync(1000);
            await screen.findByText('Connected to PhoneHotspot');
            expect(screen.getAllByRole('button', { name: 'Test' }).every((button) => !button.disabled)).toBe(true);
            expect(state.statusReads).toBe(4);
        } finally { unmount(); }
    });

    it.each(wifiStatusMutationPaths)(
        'does not launch WiFi status reconciliation when %s settles after unmount',
        async (operation) => {
            const pendingMutation = Promise.withResolvers();
            const { fetchMock, state } = installWifiStatusMutationFetch(operation, { pendingMutation });
            const { unmount } = render(Page);
            await screen.findByText(/Connected to HomeWifi • Slot 1/);
            await performWifiStatusMutation(operation);
            await waitFor(() => expect(state.mutations).toBe(1));
            unmount();
            const calls = fetchMock.mock.calls.length;
            pendingMutation.resolve(jsonResponse({ success: true }));
            await new Promise((resolve) => setTimeout(resolve, 0));
            expect(fetchMock.mock.calls).toHaveLength(calls);
            expect(document.body).not.toHaveTextContent('Disconnected from WiFi');
        }
    );

    it.each(Array.from({ length: 25 }, (_, gap) => gap))(
        'ignores obsolete Test success across status/mutation settlement gap %i',
        async (microtaskGap) => {
            const pendingMutation = Promise.withResolvers();
            const { oldStatus, state } = installWifiStatusMutationFetch('disconnect', {
                pendingStatus: true,
                pendingMutation
            });
            const { unmount } = render(Page);
            try {
                await screen.findByText(/Connected to HomeWifi • Slot 1/);
                await fireEvent.click(screen.getAllByRole('button', { name: 'Test' })[0]);
                await waitFor(() => expect(state.statusReads).toBe(2));
                await performWifiStatusMutation('disconnect');
                // Sweep both sides of the reader's return and the Test caller's
                // await continuation: a settled mutation invalidates both.
                oldStatus.resolve(jsonResponse(connectedWifiStatus));
                for (let i = 0; i < microtaskGap; i += 1) await Promise.resolve();
                state.committed = true;
                pendingMutation.resolve(jsonResponse({ success: true }));
                await expectReconciledWifiStatus('disconnect');
                expect(state.statusReads).toBe(3);
                expect(screen.queryByText('Connected to HomeWifi')).not.toBeInTheDocument();
            } finally { unmount(); }
        }
    );

    it.each([0, 1, 24])(
        'waits for enable confirmation before admitting restore across settlement gap %i',
        async (microtaskGap) => {
            const toggleStatus = Promise.withResolvers();
            const oldNetworks = Promise.withResolvers();
            const restore = Promise.withResolvers();
            let statusReads = 0;
            let networkReads = 0;
            const fetchMock = installDefaultFetch([
                { method: 'GET', match: '/api/wifi/status', respond: () => {
                    statusReads += 1;
                    return statusReads === 2 ? toggleStatus.promise
                        : jsonResponse({ enabled: false, state: 'disabled' });
                } },
                { method: 'GET', match: '/api/wifi/networks', respond: () => {
                    networkReads += 1;
                    return networkReads === 2 ? oldNetworks.promise : jsonResponse({ slots: defaultSlots });
                } },
                { method: 'POST', match: '/api/settings/restore', respond: () => restore.promise }
            ]);
            vi.stubGlobal('confirm', vi.fn(() => true));
            const { unmount } = render(Page);
            try {
                await waitFor(() => expect(networkReads).toBe(1));
                const toggle = wifiClientToggle();
                await fireEvent.click(toggle);
                await waitFor(() => expect(statusReads).toBe(2));
                await startRestore(JSON.stringify({ _type: 'v1simple_backup', _version: 1, wifiClientEnabled: false }));
                const restoreButton = screen.getByRole('button', { name: /restore from backup/i });
                expect(restoreButton).toBeDisabled();
                expect(fetchMock.mock.calls.some(([url]) => url === '/api/settings/restore')).toBe(false);
                toggleStatus.resolve(jsonResponse({ enabled: true, state: 'connecting', savedSSID: 'HomeWifi' }));
                await waitFor(() => expect(networkReads).toBe(2));
                expect(restoreButton).toBeDisabled();
                oldNetworks.resolve(jsonResponse({ slots: defaultSlots }));
                // Restore cannot overtake the older mutation or its readback.
                for (let i = 0; i < microtaskGap; i += 1) await Promise.resolve();
                await waitFor(() => expect(restoreButton).toBeEnabled());
                await fireEvent.click(restoreButton);
                await waitFor(() => expect(fetchMock.mock.calls.some(([url]) => url === '/api/settings/restore')).toBe(true));
                restore.resolve(jsonResponse({ success: true }));
                await waitFor(() => expect(statusReads).toBe(3));
                await waitFor(() => expect(networkReads).toBe(3));
                await waitFor(() => expect(toggle).not.toBeChecked());
                await screen.findByText('Settings restored and reloaded.');
                expect(screen.queryByText('WiFi client enabled')).not.toBeInTheDocument();
            } finally { unmount(); }
        }
    );

    it('refreshes WiFi status again when an earlier deletion commits after a later deletion', async () => {
        const firstDeletion = Promise.withResolvers();
        let deleteCalls = 0;
        let statusReads = 0;
        let activeNetworkDeleted = false;
        installDefaultFetch([
            { method: 'GET', match: '/api/wifi/status', respond: () => {
                statusReads += 1;
                return jsonResponse(activeNetworkDeleted
                    ? { enabled: true, state: 'disconnected' }
                    : connectedWifiStatus);
            } },
            { method: 'POST', match: '/api/wifi/networks/delete', respond: () => {
                deleteCalls += 1;
                return deleteCalls === 1 ? firstDeletion.promise : jsonResponse({ success: true });
            } }
        ]);
        vi.stubGlobal('confirm', vi.fn(() => true));
        const { unmount } = render(Page);
        try {
            await screen.findByText(/Connected to HomeWifi • Slot 1/);
            const deletes = screen.getAllByRole('button', { name: 'Delete' });
            await fireEvent.click(deletes[0]);
            await fireEvent.click(deletes[1]);
            await waitFor(() => expect(statusReads).toBe(2));
            expect(screen.getByRole('button', { name: 'Disconnect' })).toBeInTheDocument();
            activeNetworkDeleted = true;
            firstDeletion.resolve(jsonResponse({ success: true }));
            await expectReconciledWifiStatus('delete');
            expect(statusReads).toBe(3);
        } finally { unmount(); }
    });

    it('polls a saved-network test through terminal connection success', async () => {
        vi.useFakeTimers();
        let statusCalls = 0;
        const fetchMock = installDefaultFetch([
            {
                method: 'GET',
                match: '/api/wifi/status',
                respond: () => {
                    statusCalls += 1;
                    if (statusCalls === 1) {
                        return jsonResponse({ enabled: true, state: 'disconnected' });
                    }
                    if (statusCalls === 2) {
                        return jsonResponse({
                            enabled: true,
                            state: 'connecting',
                            savedSSID: 'HomeWifi'
                        });
                    }
                    return jsonResponse({
                        enabled: true,
                        state: 'connected',
                        connectedSSID: 'HomeWifi',
                        connectedSlotIndex: 0,
                        rssi: -48
                    });
                }
            }
        ]);
        const { unmount } = render(Page);

        await screen.findByText('Garage');
        await fireEvent.click(screen.getAllByRole('button', { name: /^Test$/i })[0]);

        await screen.findByText('Testing connection to HomeWifi...');
        expect(screen.getAllByRole('button', { name: /^Test$/i })[1]).toBeDisabled();
        await vi.advanceTimersByTimeAsync(1000);
        await screen.findByText('Connected to HomeWifi');
        expect(jsonBodies(fetchMock, '/api/wifi/networks/test').at(-1)).toEqual({ index: 0, expectedSsid: 'HomeWifi' });

        unmount();
    });

    it.each([
        ['SSID-only status', { connectedSSID: 'HomeWifi' }, 'Could not confirm connection to HomeWifi'],
        ['SSID with unknown slot', { connectedSSID: 'HomeWifi', connectedSlotIndex: null }, 'Could not confirm connection to HomeWifi'],
        ['SSID with string slot', { connectedSSID: 'HomeWifi', connectedSlotIndex: '0' }, 'Could not confirm connection to HomeWifi'],
        ['slot-only status', { connectedSlotIndex: 0 }, 'Could not confirm connection to HomeWifi'],
        ['another saved network', { connectedSSID: 'PhoneHotspot', connectedSlotIndex: 1 }, 'Connection test reached PhoneHotspot, not HomeWifi'],
        ['same SSID in another slot', { connectedSSID: 'HomeWifi', connectedSlotIndex: 1 }, 'Connection test reached slot 2. Expected slot 1.']
    ])('checks Test identity with %s', async (_label, connection, expectedMessage) => {
        let testing = false;
        installDefaultFetch([
            { method: 'POST', match: '/api/wifi/networks/test', respond: () => {
                testing = true;
                return jsonResponse({ success: true });
            } },
            { method: 'GET', match: '/api/wifi/status', respond: () => jsonResponse(testing
                ? { enabled: true, state: 'connected', ...connection }
                : { enabled: true, state: 'disconnected' }) }
        ]);
        const { unmount } = render(Page);
        try {
            await screen.findByText('Garage');
            await fireEvent.click(screen.getAllByRole('button', { name: 'Test' })[0]);
            await screen.findByText(expectedMessage);
            const wifiCard = screen.getByText('WiFi Client').closest('.surface-card');
            expect(screen.queryAllByText('Connected to HomeWifi').every((element) => wifiCard.contains(element))).toBe(true);
            expect(screen.getAllByRole('button', { name: 'Test' })
                .every((button) => !button.disabled)).toBe(true);
        } finally { unmount(); }
    });

    it('reports a saved-network test terminal failure', async () => {
        let statusCalls = 0;
        installDefaultFetch([
            {
                method: 'GET',
                match: '/api/wifi/status',
                respond: () => {
                    statusCalls += 1;
                    return jsonResponse({
                        enabled: true,
                        state: statusCalls === 1 ? 'disconnected' : 'failed'
                    });
                }
            }
        ]);
        const { unmount } = render(Page);

        await screen.findByText('Garage');
        await fireEvent.click(screen.getAllByRole('button', { name: /^Test$/i })[0]);

        await screen.findByText('Could not connect to HomeWifi');
        expect(screen.getAllByRole('button', { name: /^Test$/i })[0]).toBeEnabled();

        unmount();
    });

    it.each(['headers', 'body'])('caps stalled WiFi %s at a 20-second test deadline and permits retry', async (stall) => {
        vi.useFakeTimers();
        let statusCalls = 0;
        let stalled = true;
        const signals = [];
        installDefaultFetch([
            {
                method: 'GET',
                match: '/api/wifi/status',
                respond: ({ init }) => {
                    statusCalls += 1;
                    if (statusCalls === 1) {
                        return jsonResponse({ enabled: true, state: 'disconnected' });
                    }
                    if (!stalled) {
                        return jsonResponse({
                            enabled: true,
                            state: 'connected',
                            connectedSSID: 'HomeWifi',
                            connectedSlotIndex: 0
                        });
                    }

                    signals.push(init.signal);
                    if (stall === 'body') {
                        return new Response(new ReadableStream({
                            start(controller) {
                                init.signal.addEventListener('abort', () =>
                                    controller.error(new Error('status body aborted')), { once: true });
                            }
                        }), { status: 200, headers: { 'Content-Type': 'application/json' } });
                    }

                    return new Promise((resolve, reject) => {
                        const rejectOnAbort = () => reject(new Error('status request aborted'));
                        if (init.signal?.aborted) {
                            rejectOnAbort();
                            return;
                        }
                        init.signal?.addEventListener('abort', rejectOnAbort, { once: true });
                    });
                }
            }
        ]);
        const { unmount } = render(Page);

        await screen.findByText('Garage');
        await fireEvent.click(screen.getAllByRole('button', { name: /^Test$/i })[0]);
        await screen.findByText('Testing connection to HomeWifi...');

        await vi.advanceTimersByTimeAsync(19_999);
        expect(
            screen.queryByText('Connection test timed out for HomeWifi')
        ).not.toBeInTheDocument();

        await vi.advanceTimersByTimeAsync(1);
        expect(screen.getByText('Connection test timed out for HomeWifi')).toBeInTheDocument();
        expect(screen.getAllByRole('button', { name: /^Test$/i })[0]).toBeEnabled();
        expect(statusCalls).toBeLessThanOrEqual(9);
        expect(signals.every((signal) => signal.aborted)).toBe(true);

        stalled = false;
        await fireEvent.click(screen.getAllByRole('button', { name: /^Test$/i })[0]);
        await screen.findByText('Connected to HomeWifi');
        expect(screen.getAllByRole('button', { name: /^Test$/i })[0]).toBeEnabled();

        unmount();
    });

    it.each(['headers', 'body'])('bounds the initial WiFi status %s and recovers on a later request', async (stall) => {
        vi.useFakeTimers();
        let statusCalls = 0;
        let initialSignal;
        installDefaultFetch([
            {
                method: 'GET',
                match: '/api/wifi/status',
                respond: ({ init }) => {
                    if (++statusCalls > 1) {
                        return jsonResponse({ enabled: true, state: 'connected',
                            connectedSSID: 'HomeWifi', connectedSlotIndex: 0 });
                    }
                    initialSignal = init.signal;
                    if (stall === 'headers') {
                        return new Promise((resolve, reject) => {
                            init.signal.addEventListener('abort', () =>
                                reject(new Error('status headers aborted')), { once: true });
                        });
                    }
                    return new Response(new ReadableStream({
                        start(controller) {
                            init.signal.addEventListener('abort', () =>
                                controller.error(new Error('status body aborted')), { once: true });
                        }
                    }), { status: 200, headers: { 'Content-Type': 'application/json' } });
                }
            }
        ]);
        const { unmount } = render(Page);

        await screen.findByLabelText('AP Name');
        await vi.advanceTimersByTimeAsync(5000);
        expect(initialSignal.aborted).toBe(true);
        expect(screen.getByText('Failed to load WiFi status')).toBeInTheDocument();
        const wifiCard = screen.getByText('WiFi Client').closest('.surface-card');
        await fireEvent.click(wifiCard.querySelector('input[type="checkbox"]'));
        await screen.findByText('Garage');
        expect(screen.getByText(/Connected to HomeWifi • Slot 1/)).toBeInTheDocument();
        expect(screen.queryByText('Failed to load WiFi status')).not.toBeInTheDocument();

        unmount();
    });

    it('reorders saved network priority with move controls', async () => {
        let networkReads = 0;
        const reorderedSlots = [
            { ...defaultSlots[0], priority: 1 },
            { ...defaultSlots[1], priority: 0 },
            ...defaultSlots.slice(2)
        ];
        const fetchMock = installDefaultFetch([
            {
                method: 'GET',
                match: '/api/wifi/networks',
                respond: () =>
                    jsonResponse({ slots: networkReads++ === 0 ? defaultSlots : reorderedSlots })
            }
        ]);
        const { unmount } = render(Page);

        await screen.findByText('Phone');
        await fireEvent.click(screen.getByRole('button', { name: /move phonehotspot up/i }));

        await screen.findByText('WiFi network priority updated');
        expect(jsonBodies(fetchMock, '/api/wifi/networks/priorities')).toEqual([
            {
                updates: [
                    { index: 1, priority: 0, expectedSsid: 'PhoneHotspot', expectedPriority: 1 },
                    { index: 0, priority: 1, expectedSsid: 'HomeWifi', expectedPriority: 0 }
                ]
            }
        ]);
        const phone = screen.getByText('Phone');
        const garage = screen.getByText('Garage');
        expect(
            phone.compareDocumentPosition(garage) & Node.DOCUMENT_POSITION_FOLLOWING
        ).toBeTruthy();

        unmount();
    });

    it('includes unchanged rows in a reorder and refreshes after a competing priority change', async () => {
        const third = { ...defaultSlots[2], ssid: 'TravelWifi', label: 'Travel', configured: true };
        const initialSlots = [...defaultSlots.slice(0, 2), third, defaultSlots[3]];
        const currentSlots = [...initialSlots.slice(0, 2), { ...third, priority: 3 }, initialSlots[3]];
        let conflicted = false;
        const fetchMock = installDefaultFetch([
            { method: 'GET', match: '/api/wifi/networks', respond: () =>
                jsonResponse({ slots: conflicted ? currentSlots : initialSlots }) },
            { method: 'POST', match: '/api/wifi/networks/priorities', respond: () => {
                conflicted = true;
                return jsonResponse({ error: 'priority_conflict' }, 409);
            } }
        ]);
        const { unmount } = render(Page);
        try {
            await screen.findByText('Travel');
            await fireEvent.click(screen.getByRole('button', { name: 'Move PhoneHotspot up' }));
            await screen.findByText('Saved WiFi networks changed. Review the list before trying again.');
            expect(jsonBodies(fetchMock, '/api/wifi/networks/priorities')).toEqual([{
                updates: [
                    { index: 1, priority: 0, expectedSsid: 'PhoneHotspot', expectedPriority: 1 },
                    { index: 0, priority: 1, expectedSsid: 'HomeWifi', expectedPriority: 0 },
                    { index: 2, priority: 2, expectedSsid: 'TravelWifi', expectedPriority: 2 }
                ]
            }]);
            expect(screen.getByText('Travel').closest('.rounded-box')).toHaveTextContent('Priority 3');
            expect(screen.getByText('Garage').closest('.rounded-box')).toHaveTextContent('Priority 0');
        } finally { unmount(); }
    });

    it.each([
        { lastConnectedAtSec: 200 },
        { lastConnectedOrder: 200, lastConnectedAtSec: 50 }
    ])('orders equal priorities by device connection order %j', async (order) => {
        const slots = [
            defaultSlots[0],
            { ...defaultSlots[1], priority: 0, ...order },
            { index: 2, ssid: '' },
            defaultSlots[3]
        ];
        const fetchMock = installDefaultFetch([], { slots });
        const { unmount } = render(Page);
        try {
            const phone = await screen.findByText('Phone');
            const garage = screen.getByText('Garage');
            expect(phone.compareDocumentPosition(garage) & Node.DOCUMENT_POSITION_FOLLOWING).toBeTruthy();
            expect(screen.getByRole('button', { name: 'Move PhoneHotspot up' })).toBeDisabled();
            await fireEvent.click(screen.getByRole('button', { name: 'Move HomeWifi up' }));
            await screen.findByText('WiFi network priority updated');
            expect(jsonBodies(fetchMock, '/api/wifi/networks/priorities')).toEqual([{
                updates: [
                    { index: 0, priority: 0, expectedSsid: 'HomeWifi', expectedPriority: 0 },
                    { index: 1, priority: 1, expectedSsid: 'PhoneHotspot', expectedPriority: 0 }
                ]
            }]);
        } finally { unmount(); }
    });

    it.each(['acknowledged', 'lost'])('keeps a label-only draft from overwriting a reorder with %s reply', async (reply) => {
        let slots = defaultSlots;
        const priorityAck = Promise.withResolvers();
        const calls = installDefaultFetch([
            { method: 'GET', match: '/api/wifi/networks', respond: () => jsonResponse({ slots }) },
            { method: 'POST', match: '/api/wifi/networks/priorities', respond: ({ init }) => {
                const { updates } = JSON.parse(init.body);
                slots = slots.map((slot) => ({ ...slot, ...updates.find(({ index }) => index === slot.index) }));
                return priorityAck.promise;
            } },
            { method: 'POST', match: '/api/wifi/networks', respond: ({ init }) => {
                const { index, expectedSsid, ...changes } = JSON.parse(init.body);
                if (slots[index]?.ssid !== expectedSsid) return jsonResponse({}, 409);
                slots = slots.map((slot) => slot.index === index ? { ...slot, ...changes } : slot);
                return jsonResponse({ success: true, index });
            } }
        ]);
        const { unmount } = render(Page);
        try {
            const garage = (await screen.findByText('Garage')).closest('.rounded-box');
            await fireEvent.click(screen.getByRole('button', { name: 'Move PhoneHotspot up' }));
            await fireEvent.click(within(garage).getByRole('button', { name: 'Edit' }));
            const priority = screen.getByLabelText('Priority');
            expect(priority).toHaveValue(0);
            await fireEvent.input(screen.getByLabelText('Label'), { target: { value: 'Garage renamed' } });
            if (reply === 'acknowledged') priorityAck.resolve(jsonResponse({ success: true }));
            else priorityAck.reject(new Error('Reorder reply lost after commit'));
            await waitFor(() => expect(priority).toHaveValue(1));
            expect(screen.getByLabelText('Label')).toHaveValue('Garage renamed');
            await fireEvent.click(within(screen.getByRole('dialog')).getByRole('button', { name: 'Save', exact: true }));
            await screen.findByText('Saved HomeWifi');
            expect(jsonBodies(calls, '/api/wifi/networks')).toEqual([
                { index: 0, expectedSsid: 'HomeWifi', ssid: 'HomeWifi', label: 'Garage renamed', expectedLabel: 'Garage' }
            ]);
            expect(slots.filter((slot) => slot.configured).map((slot) => slot.priority)).toEqual([1, 0]);
        } finally { unmount(); }
    });

    it('reconciles an indexed editor when the server rejects a replaced slot', async () => {
        let slots = defaultSlots;
        let writes = 0;
        const calls = installDefaultFetch([
            { method: 'GET', match: '/api/wifi/networks', respond: () => jsonResponse({ slots }) },
            { method: 'POST', match: '/api/wifi/networks', respond: ({ init }) => {
                const { index, expectedSsid } = JSON.parse(init.body);
                if (slots[index]?.ssid !== expectedSsid) return jsonResponse({}, 409);
                writes += 1;
                return jsonResponse({ success: true, index });
            } }
        ]);
        const { unmount } = render(Page);
        try {
            const garage = (await screen.findByText('Garage')).closest('.rounded-box');
            await fireEvent.click(within(garage).getByRole('button', { name: 'Edit' }));
            slots = [{ ...slots[0], ssid: 'ReplacementWifi', label: 'Replacement', priority: 3 }, ...slots.slice(1)];
            await fireEvent.input(screen.getByLabelText('Label'), { target: { value: 'Stale name' } });
            const save = within(screen.getByRole('dialog')).getByRole('button', { name: 'Save', exact: true });
            await fireEvent.click(save);
            await screen.findByText(/This saved network slot changed/);
            expect(save).toBeDisabled();
            expect(screen.getByLabelText('Label')).toHaveValue('Stale name');
            expect(writes).toBe(0);
            expect(jsonBodies(calls, '/api/wifi/networks')).toHaveLength(1);
        } finally { unmount(); }
    });

    it('asks for an explicit choice if an implicit priority cannot append', async () => {
        const slots = [{ ...defaultSlots[0], priority: 255 }, ...defaultSlots.slice(1)];
        const calls = installDefaultFetch([], { slots });
        const { unmount } = render(Page);
        try {
            await openManualEditor();
            await fireEvent.input(screen.getByLabelText('SSID'), { target: { value: 'NewWifi' } });
            const save = within(screen.getByRole('dialog')).getByRole('button', { name: 'Save', exact: true });
            expect(screen.getByText('Choose a priority for this network or reorder saved networks first.')).toBeInTheDocument();
            expect(save).toBeDisabled();
            await fireEvent.input(screen.getByLabelText('Priority'), { target: { value: '5' } });
            await fireEvent.click(save);
            await screen.findByText('Saved NewWifi');
            expect(jsonBodies(calls, '/api/wifi/networks').at(-1)).toMatchObject({ ssid: 'NewWifi', priority: 5 });
        } finally { unmount(); }
    });

    for (const [label, response] of [
        ['400 response', () => jsonResponse({ error: 'invalid update' }, 400)],
        ['500 response', () => jsonResponse({ error: 'persistence failed' }, 500)],
        ['network failure', () => Promise.reject(new Error('connection lost'))]
    ]) {
        it(`restores authoritative WiFi priority after ${label}`, async () => {
            let networkReads = 0;
            const fetchMock = installDefaultFetch([
                {
                    method: 'GET',
                    match: '/api/wifi/networks',
                    respond: () => {
                        networkReads += 1;
                        return jsonResponse({ slots: defaultSlots });
                    }
                },
                {
                    method: 'POST',
                    match: '/api/wifi/networks/priorities',
                    respond: response
                }
            ]);
            const { unmount } = render(Page);

            await screen.findByText('Phone');
            await fireEvent.click(screen.getByRole('button', { name: /move phonehotspot up/i }));

            await screen.findByText('Failed to reorder WiFi networks');
            await waitFor(() => expect(networkReads).toBeGreaterThanOrEqual(2));
            expect(jsonBodies(fetchMock, '/api/wifi/networks/priorities')).toEqual([
                {
                    updates: [
                        { index: 1, priority: 0, expectedSsid: 'PhoneHotspot', expectedPriority: 1 },
                        { index: 0, priority: 1, expectedSsid: 'HomeWifi', expectedPriority: 0 }
                    ]
                }
            ]);
            const garage = screen.getByText('Garage');
            const phone = screen.getByText('Phone');
            expect(
                garage.compareDocumentPosition(phone) & Node.DOCUMENT_POSITION_FOLLOWING
            ).toBeTruthy();
            expect((document.body.textContent.match(/Priority 0/g) || []).length).toBe(1);
            expect((document.body.textContent.match(/Priority 1/g) || []).length).toBe(1);

            unmount();
        });
    }

    it('pins the currently connected network with RSSI', async () => {
        installDefaultFetch([], {
            wifiStatus: {
                enabled: true,
                state: 'connected',
                connectedSSID: '',
                connectedSlotIndex: 1,
                ip: '192.168.1.50',
                rssi: -55
            }
        });
        const { unmount } = render(Page);

        const phone = await screen.findByText('Phone');
        const garage = await screen.findByText('Garage');
        expect(
            phone.compareDocumentPosition(garage) & Node.DOCUMENT_POSITION_FOLLOWING
        ).toBeTruthy();
        expect(screen.getByText('Connected')).toBeInTheDocument();
        expect(screen.getByText(/Slot 2 \(Phone\)/)).toBeInTheDocument();
        expect(screen.getAllByText('-55 dBm').length).toBeGreaterThan(0);

        unmount();
    });

    it('keeps an old physical connection separate from the replacement saved in its slot', async () => {
        const slots = defaultSlots.map((slot) => slot.index === 0
            ? { ...slot, ssid: 'ReplacementWifi', label: 'Replacement' } : slot);
        installDefaultFetch([], { slots, wifiStatus: connectedWifiStatus });
        const { unmount } = render(Page);
        try {
            const replacement = (await screen.findByText('Replacement')).closest('.rounded-box');
            expect(within(replacement).getByText('Saved')).toBeInTheDocument();
            expect(within(replacement).queryByText('Connected')).not.toBeInTheDocument();
            expect(screen.getByText(/Connected to HomeWifi/)).toBeInTheDocument();
            expect(screen.queryByText(/Slot 1 \(Replacement\)/)).not.toBeInTheDocument();
        } finally { unmount(); }
    });

    // Connection fields disappear when the STA link drops; stale values must
    // not badge the disconnected network during a new connection attempt.
    it.each([true, undefined, 0])('drops stale connection fields after disconnect with enabled=%s', async (enabled) => {
        let disconnected = false;
        installDefaultFetch([
            {
                method: 'POST',
                match: '/api/wifi/disconnect',
                respond: () => {
                    disconnected = true;
                    return jsonResponse({ success: true });
                }
            },
            {
                method: 'GET',
                match: '/api/wifi/status',
                respond: () =>
                    disconnected
                        ? // Link down, now reconnecting elsewhere: no connection fields at all.
                          jsonResponse({
                              enabled,
                              state: 'connecting',
                              savedSSID: 'HomeWifi', pendingSSID: 'PhoneHotspot', pendingSlotIndex: 1
                          })
                        : jsonResponse({
                              enabled: true,
                              state: 'connected',
                              savedSSID: 'HomeWifi',
                              connectedSSID: 'HomeWifi',
                              connectedSlotIndex: 0,
                              ip: '192.168.1.50',
                              rssi: -48
                          })
            }
        ]);
        const { unmount } = render(Page);

        await screen.findByText('Garage');
        expect(screen.getAllByText('-48 dBm').length).toBeGreaterThan(0);

        await fireEvent.click(await screen.findByRole('button', { name: /^Disconnect$/i }));
        await screen.findByText('Disconnected from WiFi');

        // Only the network actually being connected to may carry the badge. With the
        // stale connectedSSID retained, Garage picked one up too.
        const connecting = await screen.findAllByText('Connecting');
        expect(connecting).toHaveLength(1);
        expect(screen.getByText('Phone').closest('.rounded-box')).toContainElement(connecting[0]);
        expect(screen.queryByText('-48 dBm')).not.toBeInTheDocument();

        unmount();
    });

    it('saves a network picked from scan results', async () => {
        vi.useFakeTimers();
        const fetchMock = installDefaultFetch(apiFixtureMatchers('wifi_scan_success'));
        const { unmount } = render(Page);

        await openScanModal();
        await vi.advanceTimersByTimeAsync(1000);
        await vi.advanceTimersByTimeAsync(1000);
        await fireEvent.click(await screen.findByRole('button', { name: /BenchAP/i }));
        await fireEvent.input(await screen.findByLabelText('Password'), {
            target: { value: 'bench-secret' }
        });
        await fireEvent.click(screen.getByRole('button', { name: /^Save Network$/i }));

        await screen.findByText('Saved BenchAP');
        expect(jsonBodies(fetchMock, '/api/wifi/networks').at(-1)).toEqual({
            ssid: 'BenchAP',
            password: 'bench-secret'
        });

        unmount();
    });

    it('clears the saved password when the same SSID is selected as an open network', async () => {
        let savedPassword = 'previous-network-secret';
        const fetchMock = installDefaultFetch([
            {
                method: 'POST',
                match: '/api/wifi/scan',
                respond: jsonResponse({
                    scanning: false,
                    networks: [{ ssid: 'HomeWifi', secure: false, rssi: -35 }]
                })
            },
            {
                method: 'POST',
                match: '/api/wifi/networks',
                respond: ({ init }) => {
                    const body = JSON.parse(init.body);
                    // Match the firmware contract: omission preserves a saved password.
                    if (Object.hasOwn(body, 'password')) savedPassword = body.password;
                    return jsonResponse({ success: true, index: 0 });
                }
            },
            {
                method: 'GET',
                match: '/api/wifi/networks',
                respond: () => jsonResponse({
                    slots: defaultSlots.map((slot) => slot.index === 0
                        ? { ...slot, hasPassword: savedPassword.length > 0 }
                        : slot)
                })
            }
        ]);
        const { unmount } = render(Page);

        await openScanModal();
        await fireEvent.click(await screen.findByRole('button', { name: /HomeWifi.*dBm/ }));
        await screen.findByText('This is an open network');
        expect(screen.queryByLabelText('Password')).not.toBeInTheDocument();
        await fireEvent.click(screen.getByRole('button', { name: /^Save Network$/ }));

        await screen.findByText('Saved HomeWifi');
        expect(jsonBodies(fetchMock, '/api/wifi/networks').at(-1)).toMatchObject({
            index: 0,
            expectedSsid: 'HomeWifi',
            ssid: 'HomeWifi',
            password: ''
        });
        expect(savedPassword).toBe('');
        await waitFor(() => {
            expect(screen.getByText('Garage').closest('.rounded-box')).toHaveTextContent('open/no saved password');
        });

        unmount();
    });

    it.each([
        ['manual', 'conflict'], ['manual', 'lost reply'],
        ['scan', 'conflict'], ['scan', 'lost reply']
    ])('keeps an unseen %s add from updating a network after a %s', async (mode, outcome) => {
        let appeared = false;
        const currentSlots = defaultSlots.map((slot) => slot.index === 2
            ? { ...slot, ssid: 'AppearedWifi', label: 'Saved elsewhere', configured: true, hasPassword: true }
            : slot);
        const fetchMock = installDefaultFetch([
            { method: 'GET', match: '/api/wifi/networks', respond: () =>
                jsonResponse({ slots: appeared ? currentSlots : defaultSlots }) },
            { method: 'POST', match: '/api/wifi/scan', respond: jsonResponse({
                scanning: false, networks: [{ ssid: 'AppearedWifi', secure: true, rssi: -35 }]
            }) },
            { method: 'POST', match: '/api/wifi/networks', respond: () => {
                appeared = true;
                if (outcome === 'lost reply') throw new Error('Save reply lost');
                return jsonResponse({ error: 'network_slot_changed' }, 409);
            } }
        ]);
        const { unmount } = render(Page);
        try {
            if (mode === 'manual') {
                await openManualEditor();
                await fireEvent.input(screen.getByLabelText('SSID'), { target: { value: 'AppearedWifi' } });
            } else {
                await openScanModal();
                await fireEvent.click(await screen.findByRole('button', { name: /AppearedWifi.*dBm/ }));
            }
            const password = screen.getByLabelText('Password');
            await fireEvent.input(password, { target: { value: 'placeholder' } });
            const save = within(screen.getByRole('dialog')).getByRole('button', { name: /^Save( Network)?$/ });
            await fireEvent.click(save);
            await screen.findByText(mode === 'manual' ? /This network is already saved/ : /This saved network slot changed/);
            expect(password).toHaveValue('placeholder');
            expect(save).toBeDisabled();
            await fireEvent.click(save);
            expect(jsonBodies(fetchMock, '/api/wifi/networks')).toEqual([{
                ssid: 'AppearedWifi',
                password: 'placeholder',
                ...(mode === 'manual' ? { label: '' } : {})
            }]);
        } finally { unmount(); }
    });

    it('uses captured enable success and status-refetch responses', async () => {
        const fetchMock = installDefaultFetch(apiFixtureMatchers('wifi_enable_success'));
        const { unmount } = render(Page);

        await screen.findByText(/WiFi client is disabled/i);
        const wifiCard = (await screen.findByText('WiFi Client')).closest('.surface-card');
        const toggle = wifiCard.querySelector('input[type="checkbox"]');
        expect(toggle).not.toBeChecked();

        await fireEvent.click(toggle);

        await screen.findByText('WiFi client enabled');
        expect(toggle).toBeChecked();
        expect(fetchMock.mock.calls.filter(([url]) => url === '/api/wifi/status')).toHaveLength(2);
        expect(
            fetchMock.mock.calls.some(
                ([url, init]) => url === '/api/wifi/enable' && init?.method === 'POST'
            )
        ).toBe(true);

        unmount();
    });

    it('keeps the captured enable state disabled after a failed connection attempt', async () => {
        const fetchMock = installDefaultFetch(apiFixtureMatchers('wifi_enable_failure'));
        const first = render(Page);

        await screen.findByText(/WiFi client is disabled/i);
        const firstCard = (await screen.findByText('WiFi Client')).closest('.surface-card');
        const firstToggle = firstCard.querySelector('input[type="checkbox"]');
        expect(firstToggle).not.toBeChecked();

        await fireEvent.click(firstToggle);

        await screen.findByText('Failed to change WiFi setting');
        expect(firstToggle).not.toBeChecked();
        expect(fetchMock.mock.calls.filter(([url]) => url === '/api/wifi/status')).toHaveLength(2);
        expect(fetchMock.mock.calls.filter(([url]) => url === '/api/wifi/networks')).toHaveLength(
            2
        );

        first.unmount();
    });

    it('reconciles WiFi status after the enable request rejects', async () => {
        let statusCalls = 0;
        const fetchMock = installDefaultFetch([
            {
                method: 'GET',
                match: '/api/wifi/status',
                respond: () => {
                    statusCalls += 1;
                    return statusCalls === 1
                        ? jsonResponse({ enabled: false, state: 'disabled' })
                        : jsonResponse({ enabled: true, state: 'connecting' });
                }
            },
            {
                method: 'POST',
                match: '/api/wifi/enable',
                respond: () => Promise.reject(new Error('request lost'))
            }
        ]);
        const { unmount } = render(Page);

        await screen.findByText(/WiFi client is disabled/i);
        const wifiCard = (await screen.findByText('WiFi Client')).closest('.surface-card');
        const toggle = wifiCard.querySelector('input[type="checkbox"]');

        await fireEvent.click(toggle);

        await screen.findByText('Connection error');
        expect(statusCalls).toBe(2);
        expect(toggle).toBeChecked();
        expect(fetchMock.mock.calls.filter(([url]) => url === '/api/wifi/status')).toHaveLength(2);

        unmount();
    });

    it('does not publish a pre-mutation status when forced reconciliation fails', async () => {
        const activeStatus = Promise.withResolvers();
        let statusCalls = 0;
        const fetchMock = installDefaultFetch([
            {
                method: 'GET',
                match: '/api/wifi/status',
                respond: () => {
                    statusCalls += 1;
                    return statusCalls === 1
                        ? activeStatus.promise
                        : Promise.reject(new Error('forced status unavailable'));
                }
            },
            {
                method: 'POST',
                match: '/api/wifi/enable',
                respond: jsonResponse({ success: false }, 500)
            }
        ]);
        const { unmount } = render(Page);

        await waitFor(() => expect(statusCalls).toBe(1));
        const wifiCard = (await screen.findByText('WiFi Client')).closest('.surface-card');
        const toggle = wifiCard.querySelector('input[type="checkbox"]');
        await fireEvent.click(toggle);

        activeStatus.resolve(jsonResponse({ enabled: true, state: 'connecting' }));

        await waitFor(() => expect(statusCalls).toBe(2));
        await screen.findByText('Failed to change WiFi setting');
        expect(toggle).not.toBeChecked();
        expect(screen.queryByText(/Connecting to/)).not.toBeInTheDocument();
        expect(fetchMock.mock.calls.filter(([url]) => url === '/api/wifi/status')).toHaveLength(2);

        unmount();
    });

    it('queues a fresh status read behind an older in-flight request', async () => {
        const staleStatus = Promise.withResolvers();
        let statusCalls = 0;
        const fetchMock = installDefaultFetch([
            {
                method: 'GET',
                match: '/api/wifi/status',
                respond: () => {
                    statusCalls += 1;
                    return statusCalls === 1
                        ? staleStatus.promise
                        : jsonResponse({ enabled: false, state: 'disabled' });
                }
            },
            {
                method: 'POST',
                match: '/api/wifi/enable',
                respond: jsonResponse({ success: false }, 500)
            }
        ]);
        const { unmount } = render(Page);

        await waitFor(() => expect(statusCalls).toBe(1));
        const wifiCard = (await screen.findByText('WiFi Client')).closest('.surface-card');
        const toggle = wifiCard.querySelector('input[type="checkbox"]');
        await fireEvent.click(toggle);

        staleStatus.resolve(jsonResponse({ enabled: true, state: 'connecting' }));

        await waitFor(() => expect(statusCalls).toBe(2));
        await screen.findByText('Failed to change WiFi setting');
        expect(toggle).not.toBeChecked();
        expect(fetchMock.mock.calls.filter(([url]) => url === '/api/wifi/status')).toHaveLength(2);

        unmount();
    });

    it('does not report enable success when status confirmation fails', async () => {
        let statusCalls = 0;
        const fetchMock = installDefaultFetch([
            {
                method: 'GET',
                match: '/api/wifi/status',
                respond: () => {
                    statusCalls += 1;
                    return statusCalls === 1
                        ? jsonResponse({ enabled: false, state: 'disabled' })
                        : Promise.reject(new Error('status unavailable'));
                }
            },
            {
                method: 'POST',
                match: '/api/wifi/enable',
                respond: jsonResponse({ success: true })
            }
        ]);
        const { unmount } = render(Page);

        await screen.findByText(/WiFi client is disabled/i);
        const wifiCard = (await screen.findByText('WiFi Client')).closest('.surface-card');
        const toggle = wifiCard.querySelector('input[type="checkbox"]');

        await fireEvent.click(toggle);

        await screen.findByText('Failed to confirm WiFi setting');
        expect(statusCalls).toBe(2);
        expect(toggle).not.toBeChecked();
        expect(screen.queryByText('WiFi client enabled')).not.toBeInTheDocument();
        expect(fetchMock.mock.calls.filter(([url]) => url === '/api/wifi/status')).toHaveLength(2);

        unmount();
    });

    it('does not confirm disable or poison state from a non-boolean enabled field', async () => {
        let statusCalls = 0;
        const fetchMock = installDefaultFetch([
            {
                method: 'GET',
                match: '/api/wifi/status',
                respond: () => {
                    statusCalls += 1;
                    return statusCalls === 1
                        ? jsonResponse({ enabled: true, state: 'connected' })
                        : jsonResponse({ enabled: null, state: 'disabled' });
                }
            },
            {
                method: 'POST',
                match: '/api/wifi/enable',
                respond: jsonResponse({ success: true })
            }
        ]);
        const { unmount } = render(Page);

        const wifiCard = (await screen.findByText('WiFi Client')).closest('.surface-card');
        const toggle = wifiCard.querySelector('input[type="checkbox"]');
        await waitFor(() => expect(toggle).toBeChecked());

        await fireEvent.click(toggle);

        await screen.findByText('Failed to confirm WiFi setting');
        expect(statusCalls).toBe(2);
        expect(toggle).toBeChecked();
        expect(screen.queryByText('WiFi client disabled')).not.toBeInTheDocument();
        expect(fetchMock.mock.calls.filter(([url]) => url === '/api/wifi/status')).toHaveLength(2);

        unmount();
    });

    it('restores the last authoritative toggle state when reconciliation fails', async () => {
        let statusCalls = 0;
        const fetchMock = installDefaultFetch([
            {
                method: 'GET',
                match: '/api/wifi/status',
                respond: () => {
                    statusCalls += 1;
                    return statusCalls === 1
                        ? jsonResponse({ enabled: false, state: 'disabled' })
                        : Promise.reject(new Error('status unavailable'));
                }
            },
            {
                method: 'POST',
                match: '/api/wifi/enable',
                respond: jsonResponse({ success: false }, 500)
            }
        ]);
        const { unmount } = render(Page);

        await screen.findByText(/WiFi client is disabled/i);
        const wifiCard = (await screen.findByText('WiFi Client')).closest('.surface-card');
        const toggle = wifiCard.querySelector('input[type="checkbox"]');

        await fireEvent.click(toggle);

        await screen.findByText('Failed to change WiFi setting');
        expect(statusCalls).toBe(2);
        expect(toggle).not.toBeChecked();
        expect(fetchMock.mock.calls.filter(([url]) => url === '/api/wifi/status')).toHaveLength(2);

        unmount();
    });

    it('disables the WiFi toggle while one mutation is pending', async () => {
        const enableResponse = Promise.withResolvers();
        const fetchMock = installDefaultFetch([
            {
                method: 'GET',
                match: '/api/wifi/status',
                respond: jsonResponse({ enabled: false, state: 'disabled' })
            },
            {
                method: 'POST',
                match: '/api/wifi/enable',
                respond: () => enableResponse.promise
            }
        ]);
        const { unmount } = render(Page);

        await screen.findByText(/WiFi client is disabled/i);
        const wifiCard = (await screen.findByText('WiFi Client')).closest('.surface-card');
        const toggle = wifiCard.querySelector('input[type="checkbox"]');

        await fireEvent.click(toggle);
        const disabledWhilePending = toggle.disabled;
        const checkedWhilePending = toggle.checked;
        await fireEvent.click(toggle);
        const postCallsWhilePending = fetchMock.mock.calls.filter(
            ([url, init]) => url === '/api/wifi/enable' && init?.method === 'POST'
        ).length;

        enableResponse.resolve(jsonResponse({ success: false }, 500));
        await screen.findByText('Failed to change WiFi setting');

        expect(disabledWhilePending).toBe(true);
        expect(checkedWhilePending).toBe(false);
        expect(postCallsWhilePending).toBe(1);
        expect(toggle).not.toBeDisabled();

        unmount();
    });

    it('does not reconcile a deferred toggle after unmount', async () => {
        const enableResponse = Promise.withResolvers();
        const fetchMock = installDefaultFetch([
            {
                method: 'GET',
                match: '/api/wifi/status',
                respond: jsonResponse({ enabled: false, state: 'disabled' })
            },
            {
                method: 'POST',
                match: '/api/wifi/enable',
                respond: () => enableResponse.promise
            }
        ]);
        const view = render(Page);

        await screen.findByText(/WiFi client is disabled/i);
        await waitFor(() => {
            expect(
                fetchMock.mock.calls.filter(([url]) => url === '/api/wifi/networks')
            ).toHaveLength(1);
        });
        const wifiCard = (await screen.findByText('WiFi Client')).closest('.surface-card');
        const toggle = wifiCard.querySelector('input[type="checkbox"]');
        await fireEvent.click(toggle);

        const statusCallsBeforeUnmount = fetchMock.mock.calls.filter(
            ([url]) => url === '/api/wifi/status'
        ).length;
        const networkCallsBeforeUnmount = fetchMock.mock.calls.filter(
            ([url]) => url === '/api/wifi/networks'
        ).length;
        view.unmount();

        enableResponse.resolve(jsonResponse({ success: true }));
        await new Promise((resolve) => setTimeout(resolve, 0));

        expect(fetchMock.mock.calls.filter(([url]) => url === '/api/wifi/status')).toHaveLength(
            statusCallsBeforeUnmount
        );
        expect(fetchMock.mock.calls.filter(([url]) => url === '/api/wifi/networks')).toHaveLength(
            networkCallsBeforeUnmount
        );
    });

    it('does not launch a queued status reconciliation after unmount', async () => {
        const activeStatus = Promise.withResolvers();
        let statusCalls = 0;
        const fetchMock = installDefaultFetch([
            {
                method: 'GET',
                match: '/api/wifi/status',
                respond: () => {
                    statusCalls += 1;
                    return activeStatus.promise;
                }
            },
            {
                method: 'POST',
                match: '/api/wifi/enable',
                respond: jsonResponse({ success: true })
            }
        ]);
        const view = render(Page);

        await waitFor(() => expect(statusCalls).toBe(1));
        const wifiCard = (await screen.findByText('WiFi Client')).closest('.surface-card');
        const toggle = wifiCard.querySelector('input[type="checkbox"]');
        await fireEvent.click(toggle);
        await waitFor(() => {
            expect(
                fetchMock.mock.calls.filter(
                    ([url, init]) => url === '/api/wifi/enable' && init?.method === 'POST'
                )
            ).toHaveLength(1);
        });

        view.unmount();
        activeStatus.resolve(jsonResponse({ enabled: false, state: 'disabled' }));
        await new Promise((resolve) => setTimeout(resolve, 0));

        expect(statusCalls).toBe(1);
        expect(fetchMock.mock.calls.filter(([url]) => url === '/api/wifi/status')).toHaveLength(1);
    });

    it('uses native saved-network cancellation without abandoning a pending save', async () => {
        const pending = Promise.withResolvers();
        const fetchMock = installDefaultFetch([{
            method: 'POST', match: '/api/wifi/networks', respond: () => pending.promise
        }]);
        const view = render(Page);
        await openManualEditor();
        const dialog = screen.getByRole('dialog', { name: 'Add Saved Network' });
        expect(dialog).toHaveAttribute('open');
        await fireEvent.input(screen.getByLabelText('SSID'), { target: { value: 'Draft network' } });
        await fireEvent.click(screen.getByRole('button', { name: /^Save$/ }));
        expect(await fireEvent(dialog, new Event('cancel', { cancelable: true }))).toBe(false);
        expect(dialog).toBeInTheDocument();
        expect(screen.getByRole('button', { name: 'Cancel' })).toBeDisabled();
        expect(screen.getByLabelText('SSID')).toHaveValue('Draft network');
        pending.resolve(jsonResponse({ error: 'Save failed' }, 500));
        await waitFor(() => expect(screen.getByRole('button', { name: 'Cancel' })).toBeEnabled());
        await fireEvent(dialog, new Event('cancel', { cancelable: true }));
        expect(screen.queryByRole('dialog')).not.toBeInTheDocument();
        expect(jsonBodies(fetchMock, '/api/wifi/networks')).toHaveLength(1);
        view.unmount();
    });

    it('cancels the native WiFi loading dialog without reopening when the chunk arrives', async () => {
        const deferred = Promise.withResolvers();
        vi.spyOn(settingsLazyComponents, 'loadSettingsWifiModal').mockReturnValue(deferred.promise);
        installDefaultFetch();
        const view = render(Page);
        await fireEvent.click((await screen.findAllByRole('button', { name: /pick from scan/i }))[0]);
        const dialog = screen.getByRole('dialog', { name: 'Loading WiFi picker' });
        expect(dialog).toHaveAttribute('open');
        await fireEvent(dialog, new Event('cancel', { cancelable: true }));
        expect(screen.queryByRole('dialog')).not.toBeInTheDocument();
        deferred.resolve(await import('#lib/features/settings/SettingsWifiModal.svelte'));
        await new Promise((resolve) => setTimeout(resolve, 0));
        expect(screen.queryByRole('dialog')).not.toBeInTheDocument();
        view.unmount();
    });

    it('lazy-loads the WiFi scan modal on first open and reuses it after closing', async () => {
        const deferred = Promise.withResolvers();
        const wifiModalLoader = vi
            .spyOn(settingsLazyComponents, 'loadSettingsWifiModal')
            .mockReturnValue(deferred.promise);
        installDefaultFetch();
        const { unmount } = render(Page);

        expect(wifiModalLoader).not.toHaveBeenCalled();
        await fireEvent.click(
            (await screen.findAllByRole('button', { name: /pick from scan/i }))[0]
        );

        expect(wifiModalLoader).toHaveBeenCalledTimes(1);
        await screen.findByText('Loading WiFi modal...');
        const loadingDialog = screen.getByRole('dialog', { name: 'Loading WiFi picker' });
        expect(loadingDialog).toHaveAttribute('open');

        deferred.resolve(await import('#lib/features/settings/SettingsWifiModal.svelte'));
        await screen.findByText('Pick WiFi Network to Save');
        expect(loadingDialog).not.toBeInTheDocument();
        expect(screen.getByRole('dialog', { name: 'Pick WiFi Network to Save' })).toHaveAttribute('open');
        await fireEvent.click(screen.getByRole('button', { name: /^Close$/i }));
        await waitFor(() => {
            expect(screen.queryByText('Pick WiFi Network to Save')).toBeNull();
        });

        await fireEvent.click(screen.getAllByRole('button', { name: /pick from scan/i })[0]);
        await screen.findByText('Pick WiFi Network to Save');
        expect(wifiModalLoader).toHaveBeenCalledTimes(1);

        unmount();
    });

    it('does not poll before the scan POST settles', async () => {
        vi.useFakeTimers();
        const scanPost = Promise.withResolvers();
        let getCalls = 0;
        installDefaultFetch([
            {
                method: 'POST',
                match: '/api/wifi/scan',
                respond: () => scanPost.promise
            },
            {
                method: 'GET',
                match: '/api/wifi/scan',
                respond: () => {
                    getCalls += 1;
                    return jsonResponse({
                        scanning: false,
                        networks: [{ ssid: 'DeferredAP', secure: true, rssi: -44 }]
                    });
                }
            }
        ]);
        const { unmount } = render(Page);

        await openScanModal();
        await vi.advanceTimersByTimeAsync(3000);
        expect(getCalls).toBe(0);

        scanPost.resolve(jsonResponse({ scanning: true, networks: [] }));
        await Promise.resolve();
        await vi.advanceTimersByTimeAsync(1000);

        expect(getCalls).toBe(1);
        await screen.findByRole('button', { name: /DeferredAP/i });

        await vi.advanceTimersByTimeAsync(2000);
        expect(getCalls).toBe(1);

        unmount();
    });

    it('ignores a stale scan response and polls the reopened scan', async () => {
        vi.useFakeTimers();
        let postCalls = 0;
        const reopenedPost = Promise.withResolvers();
        const staleGet = Promise.withResolvers();
        let getCalls = 0;
        installDefaultFetch([
            {
                method: 'POST',
                match: '/api/wifi/scan',
                respond: () => {
                    postCalls += 1;
                    return postCalls === 1
                        ? jsonResponse({ scanning: true, networks: [] })
                        : reopenedPost.promise;
                }
            },
            {
                method: 'GET',
                match: '/api/wifi/scan',
                respond: () => {
                    getCalls += 1;
                    if (getCalls === 1) return staleGet.promise;
                    return jsonResponse({
                        scanning: false,
                        networks: [{ ssid: 'ReopenedAP', secure: true, rssi: -42 }]
                    });
                }
            }
        ]);
        const { unmount } = render(Page);

        await openScanModal();
        await vi.advanceTimersByTimeAsync(1000);
        expect(getCalls).toBe(1);

        await fireEvent.click(screen.getByRole('button', { name: /^Close$/i }));
        await waitFor(() => {
            expect(screen.queryByText('Pick WiFi Network to Save')).not.toBeInTheDocument();
        });

        await openScanModal();
        staleGet.resolve(
            jsonResponse({
                scanning: false,
                networks: [{ ssid: 'OldAP', secure: true, rssi: -80 }]
            })
        );
        await Promise.resolve();
        await Promise.resolve();

        reopenedPost.resolve(jsonResponse({ scanning: true, networks: [] }));
        await Promise.resolve();
        await vi.advanceTimersByTimeAsync(1000);

        expect(getCalls).toBe(2);
        await screen.findByRole('button', { name: /ReopenedAP/i });
        expect(screen.queryByRole('button', { name: /OldAP/i })).not.toBeInTheDocument();

        unmount();
    });

    it('reports a non-success response when starting a WiFi scan', async () => {
        installDefaultFetch([
            {
                method: 'POST',
                match: '/api/wifi/scan',
                respond: jsonResponse({ success: false, message: 'scan unavailable' }, 503)
            }
        ]);
        const { unmount } = render(Page);

        const buttons = await screen.findAllByRole('button', { name: /pick from scan/i });
        await fireEvent.click(buttons[0]);
        await screen.findByText('Failed to start WiFi scan');
        expect(screen.queryByText('Scanning for networks...')).not.toBeInTheDocument();
        expect(screen.queryByText('Pick WiFi Network to Save')).not.toBeInTheDocument();

        unmount();
    });

    it('shows WiFi scan polling errors and clears them after a successful retry', async () => {
        vi.useFakeTimers();
        let postCalls = 0;
        installDefaultFetch([
            {
                method: 'POST',
                match: '/api/wifi/scan',
                respond: () => {
                    postCalls += 1;
                    return postCalls === 1
                        ? jsonResponse({ scanning: true, networks: [] })
                        : jsonResponse({
                              scanning: false,
                              networks: [{ ssid: 'RecoveredAP', secure: true, rssi: -38 }]
                          });
                }
            },
            {
                method: 'GET',
                match: '/api/wifi/scan',
                respond: jsonResponse({ error: 'scan failed' }, 500)
            }
        ]);
        const { unmount } = render(Page);

        await openScanModal();
        await vi.advanceTimersByTimeAsync(1000);

        await screen.findByText('Failed to update WiFi scan');
        expect(screen.queryByText('Pick WiFi Network to Save')).not.toBeInTheDocument();

        const retryButtons = await screen.findAllByRole('button', { name: /pick from scan/i });
        await fireEvent.click(retryButtons[0]);

        await screen.findByRole('button', { name: /RecoveredAP/i });
        expect(screen.queryByText('Failed to update WiFi scan')).not.toBeInTheDocument();

        unmount();
    });

    it('does not claim a disconnect succeeded when the API rejects it', async () => {
        installDefaultFetch(
            [
                {
                    method: 'POST',
                    match: '/api/wifi/disconnect',
                    respond: jsonResponse({ success: false, message: 'disconnect failed' }, 500)
                }
            ],
            {
                wifiStatus: {
                    enabled: true,
                    state: 'connected',
                    connectedSSID: 'HomeWifi',
                    connectedSlotIndex: 0,
                    ip: '192.168.1.50',
                    rssi: -50
                }
            }
        );
        const { unmount } = render(Page);

        await fireEvent.click(await screen.findByRole('button', { name: /^Disconnect$/i }));

        await screen.findByText('Failed to disconnect');
        expect(screen.queryByText('Disconnected from WiFi')).not.toBeInTheDocument();

        unmount();
    });

    it('saves only a changed shutdown timer and waits for device readback', async () => {
        let shutdownMinutes = 0;
        const fetchMock = installDefaultFetch([
            {
                method: 'GET',
                match: '/api/device/settings',
                respond: () => jsonResponse({ ap_ssid: 'V1', ap_password: '********',
                    autoPowerOffMinutes: shutdownMinutes, apTimeoutMinutes: 0 })
            },
            {
                method: 'POST',
                match: '/api/device/settings',
                respond: ({ init }) => {
                    shutdownMinutes = Number(init.body.get('autoPowerOffMinutes'));
                    return jsonResponse({ success: true });
                }
            }
        ]);
        const { unmount } = render(Page);

        try {
            const powerOff = await screen.findByLabelText(/minutes after disconnect/i);
            const save = screen.getByRole('button', { name: /save settings/i });
            expect(screen.getByLabelText('AP Password')).toHaveValue('');
            await fireEvent.click(save);
            expect(screen.getByText('No changes to save.')).toBeInTheDocument();
            expect(fetchMock.mock.calls.filter(([url, init]) =>
                url === '/api/device/settings' && init?.method === 'POST')).toHaveLength(0);
            await fireEvent.input(powerOff, { target: { value: '10' } });
            await fireEvent.click(save);
            await screen.findByText('Settings saved!');
            const requests = fetchMock.mock.calls.filter(([url]) => url === '/api/device/settings');
            expect(requests).toHaveLength(3);
            expect(Object.fromEntries(requests[1][1].body)).toEqual({ autoPowerOffMinutes: '10' });
            expect(requests[2][1]).toMatchObject({ cache: 'no-store' });
            expect(powerOff).toHaveValue(10);
        } finally {
            unmount();
        }
    });

    it('submits an explicitly entered mask as a password replacement', async () => {
        const fetchMock = installDefaultFetch();
        const { unmount } = render(Page);

        try {
            const password = await screen.findByLabelText('AP Password');
            expect(password).toHaveValue('');
            await fireEvent.input(password, { target: { value: '********' } });
            await fireEvent.click(screen.getByRole('button', { name: /save settings/i }));
            await screen.findByText('Settings saved! New AP credentials apply the next time the AP starts.');
            const post = fetchMock.mock.calls.find(([url, init]) =>
                url === '/api/device/settings' && init?.method === 'POST');
            expect(Object.fromEntries(post[1].body)).toEqual({
                ap_password_action: 'replace',
                ap_password: '********'
            });
            expect(password).toHaveValue('');
        } finally {
            unmount();
        }
    });

    it.each(['POST', 'readback'])(
        'locks settings controls during the pending %s without blocking WiFi editing',
        async (phase) => {
            const saveResponse = Promise.withResolvers();
            const readbackResponse = Promise.withResolvers();
            let settingsReads = 0;
            const fetchMock = installDefaultFetch([
                {
                    method: 'GET',
                    match: '/api/device/settings',
                    respond: () => {
                        settingsReads += 1;
                        return settingsReads === 1
                            ? jsonResponse({
                                  ap_ssid: 'V1',
                                  ap_password: 'InitialPassword',
                                  autoPowerOffMinutes: 30,
                                  apTimeoutMinutes: 15
                              })
                            : readbackResponse.promise;
                    }
                },
                {
                    method: 'POST',
                    match: '/api/device/settings',
                    respond: () => saveResponse.promise
                }
            ]);
            const { unmount } = render(Page);

            try {
                const name = await screen.findByLabelText('AP Name');
                const password = screen.getByLabelText('AP Password');
                const powerOff = screen.getByLabelText(/minutes after disconnect/i);
                const save = screen.getByRole('button', { name: /save settings/i });
                const controls = [name, password, powerOff, save];
                await screen.findByText('Garage');
                await selectRestoreFile(JSON.stringify({ _type: 'v1simple_backup', _version: 1 }));

                await fireEvent.input(name, { target: { value: 'SavedName' } });
                await fireEvent.input(password, { target: { value: 'SavedPassword' } });
                await fireEvent.input(powerOff, { target: { value: '10' } });
                await fireEvent.click(save);

                const posts = fetchMock.mock.calls.filter(
                    ([url, init]) => url === '/api/device/settings' && init?.method === 'POST'
                );
                expect(posts).toHaveLength(1);
                expect(Object.fromEntries(posts[0][1].body)).toEqual({
                    ap_ssid: 'SavedName',
                    ap_password_action: 'replace',
                    ap_password: 'SavedPassword',
                    autoPowerOffMinutes: '10'
                });

                if (phase === 'readback') {
                    saveResponse.resolve(jsonResponse({ success: true }));
                    await waitFor(() => expect(settingsReads).toBe(2));
                }

                for (const control of controls) expect(control).toBeDisabled();
                expect(screen.getByRole('button', { name: /restore from backup/i })).toBeDisabled();
                // Native interactions honor disabled fieldsets; fireEvent.input does not.
                name.focus();
                expect(name).not.toHaveFocus();

                await openManualEditor();
                const wifiName = screen.getByLabelText('SSID');
                expect(wifiName).toBeEnabled();
                await fireEvent.input(wifiName, { target: { value: 'IndependentWifiDraft' } });

                saveResponse.resolve(jsonResponse({ success: true }));
                await waitFor(() => expect(settingsReads).toBe(2));
                for (const control of controls) expect(control).toBeDisabled();
                readbackResponse.resolve(jsonResponse({
                    ap_ssid: 'SavedName',
                    ap_password: '********',
                    autoPowerOffMinutes: 10,
                    apTimeoutMinutes: 15
                }));

                await waitFor(() => expect(save).toBeEnabled());
                for (const control of controls) expect(control).toBeEnabled();
                expect(name).toHaveValue('SavedName');
                expect(password).toHaveValue('');
                expect(powerOff).toHaveValue(10);
                expect(wifiName).toHaveValue('IndependentWifiDraft');
                await fireEvent.click(screen.getByRole('button', { name: /^Cancel$/i }));
                await fireEvent.input(name, { target: { value: 'NewerDraft' } });
                expect(name).toHaveValue('NewerDraft');
            } finally {
                saveResponse.resolve(jsonResponse({ success: true }));
                readbackResponse.resolve(jsonResponse({ ap_ssid: 'SavedName' }));
                unmount();
            }
        }
    );

    it('shows API error message on save failure', async () => {
        installDefaultFetch([
            {
                method: 'POST',
                match: '/api/device/settings',
                respond: jsonResponse({ success: false }, 500)
            }
        ]);
        const { unmount } = render(Page);

        const saveButton = await screen.findByRole('button', { name: /save settings/i });
        const name = screen.getByLabelText('AP Name');
        await fireEvent.input(name, { target: { value: 'RejectedName' } });
        await fireEvent.click(saveButton);

        await screen.findByText('Failed to save settings');
        expect(saveButton).toBeEnabled();
        expect(name).toBeEnabled();
        expect(name).toHaveValue('RejectedName');
        expect(screen.getByLabelText(/minutes after disconnect/i)).toBeEnabled();
        unmount();
    });

    it.each([
        ['acknowledged', jsonResponse({ error: 'readback unavailable' }, 503)],
        ['lost', jsonResponse({ ap_ssid: 'SavedName', ap_password: '********' })],
        ['malformed', jsonResponse({ ap_ssid: 'SavedName', autoPowerOffMinutes: 30 })]
    ])('keeps a draft locked after a %s save until Retry reads complete settings',
        async (reply, failedReadback) => {
            let settingsReads = 0;
            let device = { ap_ssid: 'V1', ap_password: '********',
                autoPowerOffMinutes: 30, apTimeoutMinutes: 15 };
            const fetchMock = installDefaultFetch([
                { method: 'GET', match: '/api/device/settings', respond: () =>
                    ++settingsReads === 2 ? failedReadback : jsonResponse(device) },
                { method: 'POST', match: '/api/device/settings', respond: ({ init }) => {
                    device = { ...device, ap_ssid: init.body.get('ap_ssid') };
                    if (reply === 'lost') throw new Error('response lost after commit');
                    if (reply === 'malformed') {
                        return { ok: true, json: async () => { throw new SyntaxError('incomplete response'); } };
                    }
                    return jsonResponse({ success: true });
                } }
            ]);
            const { unmount } = render(Page);
            try {
                const name = await screen.findByLabelText('AP Name');
                const password = screen.getByLabelText('AP Password');
                await fireEvent.input(name, { target: { value: 'SavedName' } });
                await fireEvent.input(password, { target: { value: 'EnteredPassword' } });
                const save = screen.getByRole('button', { name: /save settings/i });
                await fireEvent.click(save);
                const retry = await screen.findByRole('button', { name: /retry settings/i });
                expect(settingsReads).toBe(2);
                expect(screen.queryByText(/^Settings saved/)).not.toBeInTheDocument();
                expect(name).toBeDisabled();
                expect(name).toHaveValue('SavedName');
                expect(password).toHaveValue('EnteredPassword');
                expect(save).toBeDisabled();
                await fireEvent.click(save);

                await fireEvent.click(retry);
                await waitFor(() => expect(save).toBeEnabled());
                expect(settingsReads).toBe(3);
                expect(name).toHaveValue('SavedName');
                expect(password).toHaveValue('');
                expect(fetchMock.mock.calls.filter(([url, init]) =>
                    url === '/api/device/settings' && init?.method === 'POST')).toHaveLength(1);
                if (reply !== 'acknowledged') {
                    expect(screen.getByText(/Save reply was lost or unreadable/)).toBeInTheDocument();
                    expect(screen.queryByText(/^Settings saved/)).not.toBeInTheDocument();
                }
            } finally { unmount(); }
        }
    );

    it('keeps a draft when a lost save reply is followed by different device values', async () => {
        const fetchMock = installDefaultFetch([
            { method: 'POST', match: '/api/device/settings', respond: () => {
                throw new Error('response lost before commit');
            } }
        ]);
        const { unmount } = render(Page);
        try {
            const name = await screen.findByLabelText('AP Name');
            await fireEvent.input(name, { target: { value: 'DraftName' } });
            await fireEvent.click(screen.getByRole('button', { name: /save settings/i }));
            await screen.findByText('The device reports different settings. AP name: V1. Your draft is still editable.');
            expect(name).toHaveValue('DraftName');
            expect(name).toBeEnabled();
            expect(fetchMock.mock.calls.filter(([url]) => url === '/api/device/settings')).toHaveLength(3);
        } finally { unmount(); }
    });

    it.each(['save', 'restore'])('refreshes remaining device-settings consumers after leaving during %s', async (write) => {
        const reply = Promise.withResolvers();
        const endpoint = write === 'save' ? '/api/device/settings' : '/api/settings/restore';
        const fetchMock = installDefaultFetch([
            { method: 'POST', match: endpoint, respond: () => reply.promise }
        ]);
        const deviceReads = () => fetchMock.mock.calls.filter(([url, init]) =>
            url === '/api/device/settings' && (init?.method || 'GET') === 'GET');
        vi.stubGlobal('confirm', vi.fn(() => true));
        const release = retainDeviceSettings();
        const { unmount } = render(Page);
        let mounted = true;
        try {
            const name = await screen.findByLabelText('AP Name');
            if (write === 'save') {
                await fireEvent.input(name, { target: { value: 'NextAP' } });
                await fireEvent.click(screen.getByRole('button', { name: /save settings/i }));
            } else {
                await startRestore(JSON.stringify({ _type: 'v1simple_backup', _version: 1 }));
            }
            await waitFor(() => expect(fetchMock.mock.calls.some(([url, init]) =>
                url === endpoint && init?.method === 'POST')).toBe(true));
            expect(deviceReads()).toHaveLength(1);
            unmount();
            mounted = false;
            reply.resolve(jsonResponse({ success: true }));
            await waitFor(() => expect(deviceReads()).toHaveLength(2));
            expect(deviceReads()[1][1]).toMatchObject({ cache: 'no-store' });
            expect(fetchMock.mock.calls.filter(([url, init]) =>
                url === endpoint && init?.method === 'POST')).toHaveLength(1);
        } finally {
            reply.resolve(jsonResponse({ success: true }));
            if (mounted) unmount();
            release();
        }
    });

    it('rejects invalid backup JSON before posting restore', async () => {
        const fetchMock = installDefaultFetch();
        vi.stubGlobal(
            'confirm',
            vi.fn(() => true)
        );
        const { unmount } = render(Page);

        await startRestore('{not-json');

        await screen.findByText('Selected file is not valid JSON.');
        expect(fetchMock.mock.calls.some(([url]) => url === '/api/settings/restore')).toBe(false);

        unmount();
    });

    it('rejects unrecognized backup types before posting restore', async () => {
        const fetchMock = installDefaultFetch();
        vi.stubGlobal(
            'confirm',
            vi.fn(() => true)
        );
        const { unmount } = render(Page);

        await startRestore(JSON.stringify({ _type: 'wrong_backup_type' }));

        await screen.findByText('Selected file is not a V1 Simple settings backup.');
        expect(fetchMock.mock.calls.some(([url]) => url === '/api/settings/restore')).toBe(false);

        unmount();
    });

    it('consumes captured restore success and refetches settings plus WiFi state', async () => {
        const fetchMock = installDefaultFetch(apiFixtureMatchers('settings_restore_success'));
        vi.stubGlobal(
            'confirm',
            vi.fn(() => true)
        );
        const { unmount } = render(Page);
        const payload = JSON.stringify({ _type: 'v1simple_backup', profiles: [] });

        await startRestore(payload);

        await screen.findByText('Settings restored and reloaded.');
        await waitFor(() => expect(screen.getByLabelText('AP Name')).toHaveValue('RestoredAP'));
        await screen.findByText(/SSID: RestoredWifi/);
        expect(
            fetchMock.mock.calls.some(
                ([url, init]) => url === '/api/settings/restore' && init?.body === payload
            )
        ).toBe(true);
        expect(fetchMock.mock.calls.filter(([url]) => url === '/api/device/settings')).toHaveLength(
            2
        );
        expect(fetchMock.mock.calls.filter(([url]) => url === '/api/wifi/status')).toHaveLength(2);
        expect(fetchMock.mock.calls.filter(([url]) => url === '/api/wifi/networks')).toHaveLength(
            2
        );

        unmount();
    });

    it('locks the backup picker during restore, keeps a rejected selection, and clears it after success', async () => {
        const rejected = Promise.withResolvers();
        const accepted = Promise.withResolvers();
        const replies = [rejected.promise, accepted.promise];
        const fetchMock = installDefaultFetch([{
            method: 'POST', match: '/api/settings/restore', respond: () => replies.shift()
        }]);
        vi.stubGlobal('confirm', vi.fn(() => true));
        render(Page);

        const payload = { _type: 'v1simple_backup', _version: 1 };
        const file = await selectRestoreFile(JSON.stringify(payload));
        const picker = document.querySelector('input[type="file"]');
        const restore = screen.getByRole('button', { name: /restore from backup/i });
        const setPickerValue = vi.spyOn(picker, 'value', 'set');

        await fireEvent.click(restore);
        expect(picker).toBeDisabled();
        rejected.resolve(jsonResponse({ error: 'Restore rejected' }, 400));
        await screen.findByText('Restore rejected');
        await waitFor(() => expect(restore).toBeEnabled());
        expect(picker).toBeEnabled();
        expect(picker.files[0]).toBe(file);
        expect(setPickerValue).not.toHaveBeenCalled();

        await fireEvent.click(restore);
        expect(picker).toBeDisabled();
        accepted.resolve(jsonResponse({ success: true }));
        await screen.findByText('Settings restored and reloaded.');
        expect(picker).toBeEnabled();
        expect(restore).toBeDisabled();
        expect(setPickerValue).toHaveBeenCalledExactlyOnceWith('');
        expect(jsonBodies(fetchMock, '/api/settings/restore')).toEqual([payload, payload]);
    });

    it.each(['lost response', 'malformed response', 'rejected request'])(
        'reconciles settings after a restore %s before the next Save',
        async (outcome) => {
            let backend = {
                ap_ssid: 'OldAP', ap_password: '********',
                autoPowerOffMinutes: 5, apTimeoutMinutes: 15
            };
            let settingsReads = 0;
            let saved = null;
            const committed = outcome !== 'rejected request';
            const fetchMock = installDefaultFetch([
                { method: 'GET', match: '/api/device/settings', respond: () => {
                    settingsReads += 1;
                    return jsonResponse({ ...backend });
                } },
                { method: 'POST', match: '/api/settings/restore', respond: () => {
                    if (!committed) return jsonResponse({ error: 'Backup rejected' }, 400);
                    backend = { ...backend, ap_ssid: 'RestoredAP', autoPowerOffMinutes: 30 };
                    if (outcome === 'lost response') throw new Error('response lost after commit');
                    return { ok: true, json: async () => { throw new SyntaxError('incomplete response'); } };
                } },
                { method: 'POST', match: '/api/device/settings', respond: ({ init }) => {
                    saved = Object.fromEntries(init.body);
                    backend = { ...backend, autoPowerOffMinutes: Number(saved.autoPowerOffMinutes) };
                    return jsonResponse({ success: true });
                } }
            ]);
            vi.stubGlobal('confirm', vi.fn(() => true));
            const { unmount } = render(Page);
            try {
                await screen.findByText('Garage');
                expect(screen.getByLabelText('AP Name')).toHaveValue('OldAP');
                const file = await selectRestoreFile(JSON.stringify({
                    _type: 'v1simple_backup', _version: 1,
                    apSSID: 'RestoredAP', autoPowerOffMinutes: 30
                }));
                const fileRead = vi.spyOn(file, 'text');
                await fireEvent.click(screen.getByRole('button', { name: /restore from backup/i }));
                await waitFor(() => expect(settingsReads).toBe(2));
                await waitFor(() => expect(screen.getByRole('button', { name: /save settings/i })).toBeEnabled());

                const expectedName = committed ? 'RestoredAP' : 'OldAP';
                const expectedPowerOff = committed ? 30 : 5;
                expect(fileRead).toHaveBeenCalledOnce();
                expect(screen.getByLabelText('AP Name')).toHaveValue(expectedName);
                expect(screen.getByLabelText(/minutes after disconnect/i)).toHaveValue(expectedPowerOff);
                expect(screen.queryByText('Failed to read backup file')).not.toBeInTheDocument();
                expect(screen.queryByText('Settings restored and reloaded.')).not.toBeInTheDocument();
                if (!committed) expect(screen.getByText('Backup rejected')).toBeInTheDocument();

                await fireEvent.input(screen.getByLabelText(/minutes after disconnect/i), {
                    target: { value: String(expectedPowerOff + 1) }
                });
                await fireEvent.click(screen.getByRole('button', { name: /save settings/i }));
                await screen.findByText('Settings saved!');
                expect(saved).toEqual({ autoPowerOffMinutes: String(expectedPowerOff + 1) });
                expect(backend.ap_ssid).toBe(expectedName);
                expect(backend.autoPowerOffMinutes).toBe(expectedPowerOff + 1);
                expect(fetchMock.mock.calls.filter(([url, init]) =>
                    url === '/api/settings/restore' && init?.method === 'POST')).toHaveLength(1);
            } finally { unmount(); }
        }
    );

    it.each(['HTTP failure', 'incomplete response'])(
        'keeps stale settings unavailable after restore readback %s until Retry succeeds',
        async (failure) => {
            let settingsReads = 0;
            let backend = { ap_ssid: 'OldAP', ap_password: '********', autoPowerOffMinutes: 5, apTimeoutMinutes: 15 };
            const fetchMock = installDefaultFetch([
                { method: 'GET', match: '/api/device/settings', respond: () => {
                    settingsReads += 1;
                    if (settingsReads !== 2) return jsonResponse({ ...backend });
                    return failure === 'HTTP failure'
                        ? jsonResponse({ error: 'readback unavailable' }, 500)
                        : jsonResponse({ ap_ssid: backend.ap_ssid });
                } },
                { method: 'POST', match: '/api/settings/restore', respond: () => {
                    backend = { ...backend, ap_ssid: 'RestoredAP', autoPowerOffMinutes: 30 };
                    throw new Error('response lost after commit');
                } }
            ]);
            vi.stubGlobal('confirm', vi.fn(() => true));
            const { unmount } = render(Page);
            try {
                await screen.findByText('Garage');
                await startRestore(JSON.stringify({ _type: 'v1simple_backup', _version: 1,
                    apSSID: 'RestoredAP', autoPowerOffMinutes: 30 }));
                const retry = await screen.findByRole('button', { name: /retry settings/i });
                expect(settingsReads).toBe(2);
                const save = screen.getByRole('button', { name: /save settings/i });
                expect(save).toBeDisabled();
                expect(screen.getByLabelText('AP Name')).toBeDisabled();
                expect(screen.getByLabelText('AP Password')).toBeDisabled();
                expect(screen.getByLabelText(/minutes after disconnect/i)).toBeDisabled();
                await fireEvent.click(save);
                expect(fetchMock.mock.calls.some(([url, init]) =>
                    url === '/api/device/settings' && init?.method === 'POST')).toBe(false);
                expect(backend.ap_ssid).toBe('RestoredAP');
                expect(backend.autoPowerOffMinutes).toBe(30);

                await fireEvent.click(retry);
                await screen.findByDisplayValue('RestoredAP');
                expect(screen.getByLabelText(/minutes after disconnect/i)).toHaveValue(30);
                expect(screen.getByRole('button', { name: /save settings/i })).toBeEnabled();
                await fireEvent.click(screen.getByRole('button', { name: /save settings/i }));
                expect(screen.getByText('No changes to save.')).toBeInTheDocument();
                expect(fetchMock.mock.calls.filter(([url, init]) =>
                    url === '/api/device/settings' && init?.method === 'POST')).toHaveLength(0);
            } finally { unmount(); }
        }
    );

    it('locks stale settings through the restore request and authoritative readback', async () => {
        const restoreResponse = Promise.withResolvers();
        const settingsResponse = Promise.withResolvers();
        let reads = 0;
        const fetchMock = installDefaultFetch([
            { method: 'GET', match: '/api/device/settings', respond: () => {
                reads += 1;
                return reads === 1
                    ? jsonResponse({ ap_ssid: 'OldAP', ap_password: '********',
                        autoPowerOffMinutes: 5, apTimeoutMinutes: 15 })
                    : settingsResponse.promise;
            } },
            { method: 'POST', match: '/api/settings/restore', respond: () => restoreResponse.promise }
        ]);
        vi.stubGlobal('confirm', vi.fn(() => true));
        const { unmount } = render(Page);
        const current = { ap_ssid: 'RestoredAP', ap_password: '********',
            autoPowerOffMinutes: 30, apTimeoutMinutes: 15 };
        try {
            await screen.findByText('Garage');
            const controls = [screen.getByLabelText('AP Name'), screen.getByLabelText('AP Password'),
                screen.getByLabelText(/minutes after disconnect/i),
                screen.getByRole('button', { name: /save settings/i })];
            await startRestore(JSON.stringify({ _type: 'v1simple_backup', _version: 1,
                apSSID: 'RestoredAP', autoPowerOffMinutes: 30 }));
            await waitFor(() => expect(fetchMock.mock.calls.some(([url]) =>
                url === '/api/settings/restore')).toBe(true));
            for (const control of controls) expect(control).toBeDisabled();
            await fireEvent.click(controls.at(-1));
            expect(fetchMock.mock.calls.some(([url, init]) =>
                url === '/api/device/settings' && init?.method === 'POST')).toBe(false);

            restoreResponse.resolve(jsonResponse({ success: true }));
            await waitFor(() => expect(reads).toBe(2));
            for (const control of controls) expect(control).toBeDisabled();
            expect(screen.queryByText('Settings restored and reloaded.')).not.toBeInTheDocument();
            settingsResponse.resolve(jsonResponse(current));
            await screen.findByText('Settings restored and reloaded.');
            await waitFor(() => expect(screen.getByRole('button', { name: /save settings/i })).toBeEnabled());
            expect(screen.getByLabelText('AP Name')).toHaveValue('RestoredAP');
            expect(screen.getByLabelText(/minutes after disconnect/i)).toHaveValue(30);
        } finally {
            restoreResponse.resolve(jsonResponse({ success: true }));
            settingsResponse.resolve(jsonResponse(current));
            unmount();
        }
    });

    it.each(['pending response', 'failed readback', 'missing slots', 'duplicate indexes', 'invalid index', 'invalid SSID',
        'invalid label', 'invalid priority', 'missing credential status'])(
        'retires saved-network authority across restore %s and recovers through fresh readback',
        async (scenario) => {
            const restoreResponse = Promise.withResolvers();
            const networkResponse = Promise.withResolvers();
            const restoredSlots = defaultSlots.map((slot) => slot.index === 0
                ? { ...slot, ssid: 'RestoredWifi', label: 'Restored network' } : slot);
            let restored = false;
            let retry = false;
            let reads = 0;
            const fetchMock = installDefaultFetch([
                { method: 'POST', match: '/api/settings/restore', respond: () => {
                    restored = true;
                    return restoreResponse.promise;
                } },
                { method: 'GET', match: '/api/wifi/networks', respond: () => {
                    reads += 1;
                    if (!restored) return jsonResponse({ slots: defaultSlots });
                    if (retry) return jsonResponse({ slots: restoredSlots });
                    if (scenario === 'pending response') return networkResponse.promise;
                    if (scenario === 'failed readback') return jsonResponse({ error: 'unavailable' }, 503);
                    const invalid = {
                        'missing slots': {},
                        'duplicate indexes': { slots: [defaultSlots[0], defaultSlots[0]] },
                        'invalid index': { slots: [{ ...defaultSlots[0], index: 4 }] },
                        'invalid SSID': { slots: [{ ...defaultSlots[0], ssid: null }] },
                        'invalid label': { slots: [{ ...defaultSlots[0], label: null }] },
                        'invalid priority': { slots: [{ ...defaultSlots[0], priority: undefined }] },
                        'missing credential status': { slots: [{ ...defaultSlots[0], hasPassword: undefined }] }
                    };
                    return jsonResponse(invalid[scenario]);
                } }
            ]);
            vi.stubGlobal('confirm', vi.fn(() => true));
            const { unmount } = render(Page);
            try {
                await screen.findByText('Garage');
                await startRestore(JSON.stringify({ _type: 'v1simple_backup', _version: 1,
                    wifiClientEnabled: true, wifiStaSlots: [{ index: 0, ssid: 'RestoredWifi',
                        label: 'Restored network', priority: 0 }] }));
                await waitFor(() => expect(restored).toBe(true));
                const controls = [wifiClientToggle(), ...screen.getAllByRole('button', { name: /^(Edit|Delete|Test|Enter manually|Pick from scan)$/ }),
                    screen.getByRole('button', { name: 'Move PhoneHotspot up' })];
                for (const control of controls) expect(control).toBeDisabled();
                for (const control of controls) await fireEvent.click(control);
                expect(fetchMock.mock.calls.filter(([url, init]) =>
                    String(url).startsWith('/api/wifi/') && init?.method === 'POST')).toHaveLength(0);
                expect(screen.queryByRole('dialog')).not.toBeInTheDocument();

                restoreResponse.resolve(jsonResponse({ success: true }));
                await waitFor(() => expect(reads).toBe(2));
                if (scenario === 'pending response') {
                    for (const control of controls) expect(control).toBeDisabled();
                    networkResponse.resolve(jsonResponse({ slots: restoredSlots }));
                    await screen.findByText('Settings restored and reloaded.');
                } else {
                    await screen.findByText('Failed to load saved WiFi networks');
                    await waitFor(() => expect(screen.getByRole('button', { name: 'Retry saved networks' })).toBeEnabled());
                    for (const control of controls) expect(control).toBeDisabled();
                    expect(screen.getByText(/Saved network controls are read-only/)).toBeInTheDocument();
                    retry = true;
                    await fireEvent.click(screen.getByRole('button', { name: 'Retry saved networks' }));
                }
                await screen.findByText('Restored network');
                expect(screen.queryByText('Garage')).not.toBeInTheDocument();
                const deletes = screen.getAllByRole('button', { name: 'Delete' });
                await waitFor(() => expect(deletes[0]).toBeEnabled());
                await fireEvent.click(deletes[0]);
                expect(confirm).toHaveBeenLastCalledWith('Delete saved WiFi network "RestoredWifi"?');
                expect(jsonBodies(fetchMock, '/api/wifi/networks/delete')).toEqual([{ index: 0, expectedSsid: 'RestoredWifi' }]);
            } finally {
                restoreResponse.resolve(jsonResponse({ success: true }));
                networkResponse.resolve(jsonResponse({ slots: restoredSlots }));
                unmount();
            }
        }
    );

    it.each(['manual save', 'scan save', 'delete', 'reorder', 'test'])(
        'does not let restore overtake an already submitted WiFi %s', async (operation) => {
            const pending = Promise.withResolvers();
            const path = {
                'manual save': '/api/wifi/networks', 'scan save': '/api/wifi/networks',
                delete: '/api/wifi/networks/delete', reorder: '/api/wifi/networks/priorities',
                test: '/api/wifi/networks/test'
            }[operation];
            const fetchMock = installDefaultFetch([
                { method: 'POST', match: path, respond: () => pending.promise },
                { method: 'POST', match: '/api/wifi/scan', respond: jsonResponse({ scanning: false,
                    networks: [{ ssid: 'Open network', secure: false, rssi: -30 }] }) },
                { method: 'POST', match: '/api/settings/restore', respond: jsonResponse({ success: true }) }
            ]);
            vi.stubGlobal('confirm', vi.fn(() => true));
            const { unmount } = render(Page);
            try {
                await screen.findByText('Garage');
                await selectRestoreFile(JSON.stringify({ _type: 'v1simple_backup', _version: 1 }));
                if (operation === 'delete' || operation === 'test') {
                    await fireEvent.click(screen.getAllByRole('button', { name: operation === 'delete' ? 'Delete' : 'Test' })[0]);
                } else await performSavedWifiOperation(operation);
                await waitFor(() => expect(fetchMock.mock.calls.some(([url, init]) => url === path && init?.method === 'POST')).toBe(true));
                const restore = screen.getByRole('button', { name: /restore from backup/i });
                expect(restore).toBeDisabled();
                await fireEvent.click(restore);
                expect(fetchMock.mock.calls.some(([url]) => url === '/api/settings/restore')).toBe(false);
                pending.resolve(jsonResponse({ success: true }));
                await waitFor(() => expect(restore).toBeEnabled());
                await fireEvent.click(restore);
                await screen.findByText('Settings restored and reloaded.');
                expect(fetchMock.mock.calls.filter(([url]) => url === '/api/settings/restore')).toHaveLength(1);
            } finally {
                pending.resolve(jsonResponse({ success: true }));
                unmount();
            }
        }
    );

    it.each(['editor', 'scan'])('retires the old WiFi %s draft when restore begins', async (draft) => {
        const scan = Promise.withResolvers();
        let restored = false;
        const fetchMock = installDefaultFetch([
            { method: 'POST', match: '/api/wifi/scan', respond: () => scan.promise },
            { method: 'POST', match: '/api/settings/restore', respond: () => {
                restored = true;
                return jsonResponse({ success: true });
            } },
            { method: 'GET', match: '/api/wifi/networks', respond: () => jsonResponse({
                slots: restored ? [{ ...defaultSlots[0], ssid: 'RestoredWifi', label: 'Restored network' }] : defaultSlots
            }) }
        ]);
        vi.stubGlobal('confirm', vi.fn(() => true));
        const { unmount } = render(Page);
        try {
            await screen.findByText('Garage');
            await selectRestoreFile(JSON.stringify({ _type: 'v1simple_backup', _version: 1 }));
            const restore = screen.getByRole('button', { name: /restore from backup/i });
            if (draft === 'editor') {
                await fireEvent.click(screen.getAllByRole('button', { name: 'Edit' })[0]);
                await fireEvent.input(screen.getByLabelText('SSID'), { target: { value: 'Old draft' } });
            } else {
                await fireEvent.click(screen.getAllByRole('button', { name: 'Pick from scan' })[1]);
                await screen.findByRole('dialog');
            }
            // Exercise admission even if an earlier queued click reaches the handler
            // after a modal opens; native inertness alone is not draft ownership.
            await fireEvent.click(restore);
            await screen.findByText('Settings restored and reloaded.');
            scan.resolve(jsonResponse({ scanning: false, networks: [{ ssid: 'Old scan', secure: false, rssi: -30 }] }));
            await new Promise((resolve) => setTimeout(resolve, 0));
            expect(screen.queryByRole('dialog')).not.toBeInTheDocument();
            expect(jsonBodies(fetchMock, '/api/wifi/networks')).toHaveLength(0);
            await fireEvent.click(screen.getByRole('button', { name: 'Edit' }));
            expect(screen.getByLabelText('SSID')).toHaveValue('RestoredWifi');
        } finally {
            scan.resolve(jsonResponse({ scanning: false, networks: [] }));
            unmount();
        }
    });

    it('does not let a startup network read during restore clear required post-restore readback', async () => {
        const initialStatus = Promise.withResolvers();
        const restore = Promise.withResolvers();
        let statusReads = 0;
        let networkReads = 0;
        installDefaultFetch([
            { method: 'GET', match: '/api/wifi/status', respond: () => ++statusReads === 1
                ? initialStatus.promise : jsonResponse({ enabled: true, state: 'disconnected' }) },
            { method: 'GET', match: '/api/wifi/networks', respond: () => ++networkReads === 1
                ? jsonResponse({ slots: defaultSlots }) : jsonResponse({}, 503) },
            { method: 'POST', match: '/api/settings/restore', respond: () => restore.promise }
        ]);
        vi.stubGlobal('confirm', vi.fn(() => true));
        const { unmount } = render(Page);
        try {
            await screen.findByLabelText('AP Name');
            await startRestore(JSON.stringify({ _type: 'v1simple_backup', _version: 1 }));
            initialStatus.resolve(jsonResponse({ enabled: true, state: 'disconnected' }));
            await waitFor(() => expect(networkReads).toBe(1));
            restore.resolve(jsonResponse({ success: true }));
            await screen.findByText('Failed to load saved WiFi networks');
            await waitFor(() => expect(screen.getByRole('button', { name: 'Retry saved networks' })).toBeEnabled());
            expect(screen.getAllByRole('button', { name: 'Delete' })[0]).toBeDisabled();
        } finally {
            initialStatus.resolve(jsonResponse({ enabled: true, state: 'disconnected' }));
            restore.resolve(jsonResponse({ success: true }));
            unmount();
        }
    });

    it('does not claim a complete reload when a late startup read supersedes restore readback', async () => {
        const initialStatus = Promise.withResolvers();
        const restoreNetworks = Promise.withResolvers();
        let statusReads = 0;
        let networkReads = 0;
        installDefaultFetch([
            { method: 'GET', match: '/api/wifi/status', respond: () => ++statusReads === 1
                ? initialStatus.promise : jsonResponse({ enabled: true, state: 'disconnected' }) },
            { method: 'GET', match: '/api/wifi/networks', respond: () => ++networkReads === 1
                ? restoreNetworks.promise : jsonResponse({ slots: defaultSlots }) },
            { method: 'POST', match: '/api/settings/restore', respond: jsonResponse({ success: true }) }
        ]);
        vi.stubGlobal('confirm', vi.fn(() => true));
        const { unmount } = render(Page);
        try {
            await screen.findByLabelText('AP Name');
            await startRestore(JSON.stringify({ _type: 'v1simple_backup', _version: 1 }));
            await waitFor(() => expect(networkReads).toBe(1));
            initialStatus.resolve(jsonResponse({ enabled: true, state: 'disconnected' }));
            await waitFor(() => expect(networkReads).toBe(2));
            await screen.findByText('Garage');
            restoreNetworks.resolve(jsonResponse({ slots: defaultSlots }));
            await waitFor(() => expect(screen.getByRole('button', { name: 'Retry saved networks' })).toBeEnabled());
            expect(screen.queryByText('Settings restored and reloaded.')).not.toBeInTheDocument();
            expect(screen.getAllByRole('button', { name: 'Delete' })[0]).toBeDisabled();
            await fireEvent.click(screen.getByRole('button', { name: 'Retry saved networks' }));
            await waitFor(() => expect(screen.getAllByRole('button', { name: 'Delete' })[0]).toBeEnabled());
            expect(networkReads).toBe(3);
        } finally {
            initialStatus.resolve(jsonResponse({ enabled: true, state: 'disconnected' }));
            restoreNetworks.resolve(jsonResponse({ slots: defaultSlots }));
            unmount();
        }
    });

    it('reports a local backup read failure without invalidating current settings', async () => {
        const fetchMock = installDefaultFetch();
        vi.stubGlobal('confirm', vi.fn(() => true));
        const { unmount } = render(Page);
        try {
            await screen.findByText('Garage');
            const file = await selectRestoreFile('unreadable');
            vi.spyOn(file, 'text').mockRejectedValue(new Error('file unavailable'));
            await fireEvent.click(screen.getByRole('button', { name: /restore from backup/i }));
            await screen.findByText('Failed to read backup file');
            await waitFor(() => expect(screen.getByRole('button', { name: /save settings/i })).toBeEnabled());
            expect(screen.getByLabelText('AP Name')).toHaveValue('V1');
            expect(fetchMock.mock.calls.filter(([url]) => url === '/api/device/settings')).toHaveLength(1);
            expect(fetchMock.mock.calls.some(([url]) => url === '/api/settings/restore')).toBe(false);
        } finally { unmount(); }
    });
});
