import { savedProfileBody } from '../../test/fixtures/profile.js';
import { fireEvent, render, screen, waitFor, within } from '@testing-library/svelte';
import { afterEach, beforeEach, describe, expect, it, vi } from 'vitest';

import {
    installFixtureFetchMock,
    installFetchMock,
    jsonResponse,
    textResponse
} from '../../test/fetch-mock.js';
import Page from './+page.svelte';
import wifiApiFixtures from '../../test/fixtures/wifi-api.json';

const EDIT_REVISION = savedProfileBody().editRevision;
const NEXT_REVISION = '0123456789abcde0';
const capturedV1 = wifiApiFixtures.scenarios.v1_profile_routes['GET /api/v1/snapshot'][0].body;
const previewCapture = {
    ...capturedV1,
    capabilities: { ...capturedV1.capabilities, customSweeps: true, keepCurrentVolumeOnDisconnect: true },
    settings: { ...capturedV1.settings, euro: false, customFreqs: false }
};
const kaRange = { index: 0, lowerMHz: 33800, upperMHz: 33900 };
const matchingSweepCapture = {
    sectionsAvailable: true, maxIndexAvailable: true, definitionsAvailable: true, maxIndex: 1,
    sections: [{ lowerMHz: 23908, upperMHz: 24252 }, { lowerMHz: 33398, upperMHz: 36002 }],
    effectiveDefinitions: [kaRange, { index: 1, lowerMHz: 23910, upperMHz: 24250 }]
};

function previewResponses({ settings, detector, snapshot = previewCapture }) {
    return [
        { method: 'GET', match: '/api/v1/snapshot', respond: jsonResponse(snapshot) },
        { method: 'GET', match: '/api/v1/profile?name=Daily%20Drive', respond: jsonResponse(savedProfileBody({
            name: 'Daily Drive', settings: { kBand: true, kaBand: true, ...settings }, detector
        })) }
    ];
}

async function openApplyPreview() {
    const row = (await screen.findByText('Daily Drive')).closest('.surface-panel');
    await fireEvent.click(within(row).getByRole('button', { name: /^edit$/i }));
    await fireEvent.click(await screen.findByRole('button', { name: 'Preview Apply' }));
    return within(await screen.findByRole('region', { name: 'Apply preview' }));
}

function installDefaultFetch(overrides = []) {
    return installFixtureFetchMock(['frontend_core_routes', 'v1_profile_routes'], [
        ...overrides,
        { method: 'GET', match: '/api/v1/profiles', respond: jsonResponse({
            ...wifiApiFixtures.scenarios.v1_profile_routes['GET /api/v1/profiles'][0].body,
            schemaVersion: 4
        }) }
    ]);
}

function profileCatalog(profiles) {
    return {
        schemaVersion: 4,
        detectorConfigurationOwner: 'profile',
        profiles
    };
}

function emptyOperationComponents(overrides = {}) {
    const empty = {
        requested: false, sent: false, verified: false,
        outcome: 'not_requested', reason: 'none'
    };
    return Object.fromEntries(
        ['userSettings', 'display', 'mode', 'volume', 'customFrequencies', 'factoryReset']
            .map((name) => [name, { ...empty, ...(overrides[name] || {}) }])
    );
}

describe('profiles route page', () => {
    beforeEach(() => {
        global.confirm = vi.fn(() => true);
        const storage = new Map();
        Object.defineProperty(window, 'localStorage', {
            configurable: true,
            value: {
                getItem: (key) => storage.has(key) ? storage.get(key) : null,
                setItem: (key, value) => storage.set(key, String(value)),
                removeItem: (key) => storage.delete(key),
                clear: () => storage.clear()
            }
        });
        window.localStorage.clear();
    });

    afterEach(() => {
        vi.restoreAllMocks();
    });

    it('loads saved profiles and the persisted non-live V1 snapshot', async () => {
        const fetchMock = installDefaultFetch();
        const { unmount } = render(Page);

        await screen.findByText('V1 Profiles');
        await screen.findByText('Daily Drive');
        await waitFor(() => {
            expect(fetchMock.mock.calls.some(([url]) => url === '/api/v1/profiles')).toBe(true);
            expect(fetchMock.mock.calls.some(([url]) => url === '/api/v1/snapshot')).toBe(true);
            expect(fetchMock.mock.calls.some(([url]) => url === '/api/v1/current')).toBe(false);
        });

        expect(await screen.findByText('Previous boot · not live')).toBeInTheDocument();
        expect(screen.getByText('FF FF FF FF FF FF')).toBeInTheDocument();

        unmount();
    });

    it('requests a saved profile with its encoded query name', async () => {
        const fetchMock = installDefaultFetch();
        const { unmount } = render(Page);

        const dailyDriveRow = (await screen.findByText('Daily Drive')).closest('.surface-panel');
        await fireEvent.click(within(dailyDriveRow).getByRole('button', { name: /^edit$/i }));

        await waitFor(() => {
            expect(
                fetchMock.mock.calls.some(([url]) => url === '/api/v1/profile?name=Daily%20Drive')
            ).toBe(true);
        });

        unmount();
    });

    it('copies a profile under a new name with detector settings intact', async () => {
        let savedPayload;
        installDefaultFetch([
            {
                method: 'GET', match: '/api/v1/profile?name=Daily%20Drive',
                respond: jsonResponse(savedProfileBody({
                    schemaVersion: 3, name: 'Daily Drive', description: 'Existing metadata',
                    detector: {
                        userSettings: 'value', mode: { policy: 'value', value: 2 },
                        display: 'off', volume: { policy: 'saved', main: 7, muted: 2 },
                        customFrequencies: { policy: 'unchanged' }
                    },
                    settings: { xBand: true }
                }))
            },
            {
                method: 'POST', match: '/api/v1/profile',
                respond: ({ init }) => {
                    savedPayload = JSON.parse(init.body);
                    return jsonResponse({ success: true });
                }
            }
        ]);
        const { unmount } = render(Page);

        const row = (await screen.findByText('Daily Drive')).closest('.surface-panel');
        await fireEvent.click(within(row).getByRole('button', { name: 'Copy' }));
        expect(await screen.findByLabelText('Profile Name')).toHaveValue('Daily Drive copy');
        expect(screen.getByLabelText('Main volume (0–9)')).toHaveValue(7);
        const modal = screen.getByText('Save Profile').closest('.modal-box');
        await fireEvent.click(within(modal).getByRole('button', { name: 'Save' }));

        await screen.findByText('Profile "Daily Drive copy" saved');
        expect(savedPayload.name).toBe('Daily Drive copy');
        expect(savedPayload.createOnly).toBe(true);
        expect(savedPayload.description).toBe('Existing metadata');
        expect(savedPayload.detector.display).toBe('off');
        expect(savedPayload.detector.volume).toMatchObject({ policy: 'saved', main: 7, muted: 2 });
        unmount();
    });

    it('keeps the copy editor open when another save takes the chosen name', async () => {
        installDefaultFetch([
            { method: 'GET', match: '/api/v1/profile?name=Daily%20Drive',
                respond: jsonResponse(savedProfileBody({ name: 'Daily Drive', settings: { xBand: true } })) },
            { method: 'POST', match: '/api/v1/profile', respond: jsonResponse({ error: 'Profile already exists' }, 409) }
        ]);
        const { unmount } = render(Page);

        const row = (await screen.findByText('Daily Drive')).closest('.surface-panel');
        await fireEvent.click(within(row).getByRole('button', { name: 'Copy' }));
        const modal = (await screen.findByText('Save Profile')).closest('.modal-box');
        await fireEvent.click(within(modal).getByRole('button', { name: 'Save' }));

        await screen.findByText('Failed to save: Profile already exists');
        expect(screen.getByLabelText('Profile Name')).toHaveValue('Daily Drive copy');
        unmount();
    });

    it('preserves detector policy when editing a saved profile', async () => {
        let savedPayload;
        installDefaultFetch([
            {
                method: 'GET',
                match: '/api/v1/profile?name=Daily%20Drive',
                respond: jsonResponse(savedProfileBody({
                    schemaVersion: 3,
                    name: 'Daily Drive',
                    description: 'Existing metadata',
                    detector: {
                        userSettings: 'value',
                        mode: { policy: 'value', value: 2 },
                        display: 'off',
                        volume: {
                            policy: 'temporary',
                            main: 7,
                            muted: 2,
                            feedback: 'none',
                            disconnect: 'restore_saved'
                        },
                        bluetoothLed: 'unchanged',
                        customFrequencies: { policy: 'unchanged' }
                    },
                    settings: { xBand: true }
                }))
            },
            {
                method: 'POST',
                match: '/api/v1/profile',
                respond: ({ init }) => {
                    savedPayload = JSON.parse(init.body);
                    return jsonResponse({ success: true, editRevision: NEXT_REVISION });
                }
            }
        ]);
        const { unmount } = render(Page);

        const dailyDriveRow = (await screen.findByText('Daily Drive')).closest('.surface-panel');
        await fireEvent.click(within(dailyDriveRow).getByRole('button', { name: /^edit$/i }));
        await screen.findByText('Editing profile: Daily Drive');
        await fireEvent.click(screen.getByRole('button', { name: /^save profile$/i }));

        await screen.findByText('Profile "Daily Drive" saved');
        expect(savedPayload.createOnly).toBeUndefined();
        expect(savedPayload.editRevision).toBe(EDIT_REVISION);
        expect(savedPayload.description).toBe('Existing metadata');
        expect(savedPayload.schemaVersion).toBe(4);
        expect(savedPayload.detector).toEqual({
            userSettings: 'value',
            mode: { policy: 'value', value: 2 },
            display: 'off',
            volume: {
                policy: 'temporary',
                main: 7,
                muted: 2,
                feedback: 'none',
                disconnect: 'restore_saved'
            },
            bluetoothLed: 'unchanged',
            customFrequencies: { policy: 'unchanged' }
        });
        expect(savedPayload).not.toHaveProperty('displayOn');
        expect(savedPayload).not.toHaveProperty('mainVolume');
        unmount();
    });

    it.each([
        ['unchanged', 'unchanged', 'unchanged'],
        ['on', 'on', 'unchanged'],
        ['dark', 'off', 'off'],
        ['dark_bluetooth_on', 'off', 'on'],
        ['dark_bluetooth_unchanged', 'off', 'unchanged'],
        ['bluetooth_off', 'unchanged', 'off'],
        ['bluetooth_on', 'unchanged', 'on']
    ])('saves the %s light choice without changing other profile settings', async (choice, display, bluetoothLed) => {
        let savedPayload;
        installDefaultFetch([
            {
                method: 'GET', match: '/api/v1/profile?name=Daily%20Drive',
                respond: jsonResponse(savedProfileBody({
                    schemaVersion: 3, name: 'Daily Drive', description: 'Night drive',
                    detector: {
                        userSettings: 'unchanged', mode: { policy: 'value', value: 2 },
                        display: 'off', bluetoothLed: 'on',
                        volume: { policy: 'saved', main: 0, muted: 0, feedback: 'always', disconnect: 'restore_saved' },
                        customFrequencies: { policy: 'value', definitions: [{ index: 0, lowerMHz: 24050, upperMHz: 24100 }] }
                    },
                    settings: { xBand: false, kBand: true }
                }))
            },
            {
                method: 'POST', match: '/api/v1/profile',
                respond: ({ init }) => {
                    savedPayload = JSON.parse(init.body);
                    return jsonResponse({ success: true, editRevision: NEXT_REVISION });
                }
            }
        ]);
        const { unmount } = render(Page);
        const row = (await screen.findByText('Daily Drive')).closest('.surface-panel');
        await fireEvent.click(within(row).getByRole('button', { name: /^edit$/i }));
        const lights = await screen.findByLabelText('Detector lights');
        expect(lights).toHaveValue('dark_bluetooth_on');
        await fireEvent.change(lights, { target: { value: choice } });
        await fireEvent.click(screen.getByRole('button', { name: /^save profile$/i }));
        await screen.findByText('Profile "Daily Drive" saved');
        expect(savedPayload.detector).toEqual({
            userSettings: 'unchanged', mode: { policy: 'value', value: 2 }, display, bluetoothLed,
            volume: { policy: 'saved', main: 0, muted: 0, feedback: 'always', disconnect: 'restore_saved' },
            customFrequencies: { policy: 'value', definitions: [{ index: 0, lowerMHz: 24050, upperMHz: 24100 }] }
        });
        expect(savedPayload.settings).toMatchObject({ xBand: false, kBand: true });
        expect(savedPayload.description).toBe('Night drive');
        unmount();
    });

    it('requires at least one authored band for an enabled legacy custom-frequency setting', async () => {
        installDefaultFetch([{
            method: 'GET',
            match: '/api/v1/profile?name=Daily%20Drive',
            respond: jsonResponse(savedProfileBody({
                schemaVersion: 3,
                name: 'Daily Drive',
                detector: { customFrequencies: { policy: 'unchanged' } },
                settings: { customFreqs: true }
            }))
        }]);
        const { unmount } = render(Page);

        const dailyDriveRow = (await screen.findByText('Daily Drive')).closest('.surface-panel');
        await fireEvent.click(within(dailyDriveRow).getByRole('button', { name: /^edit$/i }));

        expect(await screen.findByText(/To enable custom-frequency detection/i))
            .toBeInTheDocument();
        await fireEvent.click(screen.getByRole('button', { name: /^Frequency ranges/ }));
        await fireEvent.click(screen.getByRole('button', { name: /add k range/i }));
        expect(screen.getByLabelText('Custom 0 lower MHz')).toHaveValue(23910);
        expect(screen.queryByText(/To enable custom-frequency detection/i)).not.toBeInTheDocument();
        unmount();
    });

    it('makes profile authoring read-only while ownership migration is pending', async () => {
        installDefaultFetch([{
            method: 'GET',
            match: '/api/v1/profiles',
            respond: jsonResponse({
                schemaVersion: 1,
                detectorConfigurationOwner: 'legacy-slot',
                profiles: [{ name: 'Daily Drive', description: 'Legacy' }]
            })
        }]);
        const { unmount } = render(Page);

        await screen.findByText(/profile migration is pending/i);
        expect(screen.queryByRole('button', { name: /new profile/i })).not.toBeInTheDocument();
        expect(screen.queryByRole('button', { name: /^edit$/i })).not.toBeInTheDocument();
        expect(screen.getByRole('button', { name: /^delete$/i })).toBeInTheDocument();
        expect(screen.getByRole('button', { name: /start draft from captured settings/i })).toBeDisabled();
        unmount();
    });

    it.each(['another profile', 'the same profile'])(
        'keeps newer edits to %s when a previous save completes',
        async (nextEditor) => {
            const profiles = ['Alpha', 'Beta'].map((name) => savedProfileBody({
                name, description: `${name} original`, displayOn: true,
                settings: { xBand: true }
            }));
            let finishSave;
            let savedPayload;
            installDefaultFetch([
                { method: 'GET', match: '/api/v1/profiles', respond: jsonResponse(profileCatalog(profiles)) },
                ...profiles.map((profile) => ({
                    method: 'GET', match: `/api/v1/profile?name=${profile.name}`,
                    respond: jsonResponse(profile)
                })),
                {
                    method: 'POST', match: '/api/v1/profile',
                    respond: ({ init }) => {
                        savedPayload = JSON.parse(init.body);
                        return new Promise((resolve) => { finishSave = resolve; });
                    }
                }
            ]);
            const { unmount } = render(Page);
            try {
                const alpha = (await screen.findByText('Alpha')).closest('.surface-panel');
                await fireEvent.click(within(alpha).getByRole('button', { name: /^edit$/i }));
                await screen.findByText('Editing profile: Alpha');
                await fireEvent.input(screen.getByLabelText('Description'), {
                    target: { value: 'Alpha submitted description' }
                });
                await fireEvent.click(screen.getByRole('button', { name: /^save profile$/i }));
                await waitFor(() => expect(finishSave).toBeTypeOf('function'));

                const nextName = nextEditor === 'another profile' ? 'Beta' : 'Alpha';
                if (nextName === 'Beta') {
                    await fireEvent.click(screen.getByText(/Browse saved profiles/));
                    const beta = screen.getByText('Beta').closest('.surface-panel');
                    await fireEvent.click(within(beta).getByRole('button', { name: /^edit$/i }));
                    await screen.findByText('Editing profile: Beta');
                }
                await fireEvent.click(screen.getByLabelText('X Band'));
                await fireEvent.input(screen.getByLabelText('Description'), {
                    target: { value: 'New unsaved description' }
                });
                finishSave(jsonResponse({ success: true, editRevision: NEXT_REVISION }));

                await screen.findByText('Profile "Alpha" saved');
                expect(savedPayload).toMatchObject({
                    name: 'Alpha', description: 'Alpha submitted description',
                    settings: { xBand: true }
                });
                expect(screen.getByText(`Editing profile: ${nextName}`)).toBeInTheDocument();
                expect(screen.getByLabelText('X Band')).not.toBeChecked();
                expect(screen.getByLabelText('X Band')).toBeEnabled();
                expect(screen.getByLabelText('Description')).toHaveValue('New unsaved description');
                expect(screen.getByText('Alpha').closest('.surface-panel'))
                    .toHaveTextContent('Alpha submitted description');
                expect(screen.getByText('Beta').closest('.surface-panel'))
                    .toHaveTextContent('Beta original');

                await fireEvent.click(screen.getByRole('button', { name: /^cancel$/i }));
                expect(screen.getByLabelText('X Band')).toBeChecked();
                expect(screen.getByLabelText('X Band')).toBeDisabled();
            } finally {
                unmount();
            }
        }
    );

    it('serializes save submissions while preserving newer draft edits', async () => {
        const pending = [];
        const submitted = [];
        installDefaultFetch([
            {
                method: 'GET', match: '/api/v1/profile?name=Daily%20Drive',
                respond: jsonResponse(savedProfileBody({ name: 'Daily Drive', settings: { xBand: true } }))
            },
            {
                method: 'POST', match: '/api/v1/profile',
                respond: ({ init }) => {
                    submitted.push(JSON.parse(init.body));
                    return new Promise((resolve) => pending.push(resolve));
                }
            }
        ]);
        const { unmount } = render(Page);
        try {
            const row = (await screen.findByText('Daily Drive')).closest('.surface-panel');
            await fireEvent.click(within(row).getByRole('button', { name: /^edit$/i }));
            await screen.findByText('Editing profile: Daily Drive');
            await fireEvent.input(screen.getByLabelText('Description'), {
                target: { value: 'Earlier save' }
            });
            const save = screen.getByRole('button', { name: /^save profile$/i });
            await fireEvent.click(save);
            await waitFor(() => expect(pending).toHaveLength(1));
            await fireEvent.input(screen.getByLabelText('Description'), {
                target: { value: 'Latest save' }
            });
            await fireEvent.click(screen.getByLabelText('X Band'));
            await fireEvent.click(save);
            expect(submitted).toHaveLength(1);
            expect(save).toBeDisabled();
            expect(save).toHaveTextContent('Saving Daily Drive...');
            expect(screen.getByLabelText('Description')).toBeEnabled();
            expect(screen.getByLabelText('X Band')).toBeEnabled();

            pending[0](jsonResponse({ success: true, editRevision: NEXT_REVISION }));
            await screen.findByText('Profile "Daily Drive" saved');
            expect(screen.getByLabelText('Description')).toHaveValue('Latest save');
            expect(screen.getByLabelText('X Band')).not.toBeChecked();
            const nextSave = screen.getByRole('button', { name: /^save profile$/i });
            expect(nextSave).toBeEnabled();
            await fireEvent.click(nextSave);
            await waitFor(() => expect(pending).toHaveLength(2));
            expect(submitted[1]).toMatchObject({
                name: 'Daily Drive', description: 'Latest save', settings: { xBand: false }
            });
            pending[1](jsonResponse({ success: true, editRevision: NEXT_REVISION }));
            await waitFor(() => {
                expect(screen.getByText('Daily Drive').closest('.surface-panel'))
                    .toHaveTextContent('Latest save');
                expect(screen.queryByText('Editing profile: Daily Drive')).toBeNull();
            });
        } finally {
            for (const resolve of pending) resolve(jsonResponse({ success: true, editRevision: NEXT_REVISION }));
            unmount();
        }
    });

    it('keeps detector edits made while an earlier profile save is pending', async () => {
        const pending = [];
        const submitted = [];
        installDefaultFetch([
            {
                method: 'GET', match: '/api/v1/profile?name=Daily%20Drive',
                respond: jsonResponse(savedProfileBody({
                    name: 'Daily Drive',
                    description: 'Detector draft',
                    detector: {
                        userSettings: 'value',
                        mode: { policy: 'unchanged' },
                        display: 'unchanged',
                        volume: {
                            policy: 'temporary', main: 3, muted: 1,
                            feedback: 'none', disconnect: 'restore_saved'
                        },
                        bluetoothLed: 'unchanged',
                        customFrequencies: {
                            policy: 'value',
                            definitions: [
                                { index: 0, lowerMHz: 24050, upperMHz: 24100 },
                                { index: 1, lowerMHz: 34000, upperMHz: 34100 }
                            ]
                        }
                    },
                    settings: { xBand: true }
                }))
            },
            {
                method: 'POST', match: '/api/v1/profile',
                respond: ({ init }) => {
                    submitted.push(JSON.parse(init.body));
                    return new Promise((resolve) => pending.push(resolve));
                }
            }
        ]);
        const { unmount } = render(Page);
        try {
            const row = (await screen.findByText('Daily Drive')).closest('.surface-panel');
            await fireEvent.click(within(row).getByRole('button', { name: /^edit$/i }));
            await screen.findByText('Editing profile: Daily Drive');
            const save = screen.getByRole('button', { name: /^save profile$/i });
            await fireEvent.click(save);
            await waitFor(() => expect(pending).toHaveLength(1));

            await fireEvent.change(screen.getByLabelText('Detector volume'), {
                target: { value: 'saved' }
            });
            await fireEvent.input(screen.getByLabelText('Custom 0 lower MHz'), {
                target: { value: '24060' }
            });
            expect(submitted[0].detector).toMatchObject({
                volume: { policy: 'temporary', main: 3, muted: 1 },
                customFrequencies: {
                    policy: 'value',
                    definitions: [
                        { index: 0, lowerMHz: 24050, upperMHz: 24100 },
                        { index: 1, lowerMHz: 34000, upperMHz: 34100 }
                    ]
                }
            });

            pending[0](jsonResponse({ success: true, editRevision: NEXT_REVISION }));
            await screen.findByText('Profile "Daily Drive" saved');
            expect(screen.getByText('Editing profile: Daily Drive')).toBeInTheDocument();
            expect(screen.getByLabelText('Detector volume')).toHaveValue('saved');
            expect(screen.getByLabelText('Custom 0 lower MHz')).toHaveValue(24060);

            await fireEvent.click(screen.getByRole('button', { name: /^save profile$/i }));
            await waitFor(() => expect(pending).toHaveLength(2));
            expect(submitted[1].detector).toMatchObject({
                volume: { policy: 'saved', main: 3, muted: 1 },
                customFrequencies: {
                    policy: 'value',
                    definitions: [
                        { index: 0, lowerMHz: 24060, upperMHz: 24100 },
                        { index: 1, lowerMHz: 34000, upperMHz: 34100 }
                    ]
                }
            });
            pending[1](jsonResponse({ success: true, editRevision: NEXT_REVISION }));
            await waitFor(() => {
                expect(screen.queryByText('Editing profile: Daily Drive')).toBeNull();
            });
        } finally {
            for (const resolve of pending) resolve(jsonResponse({ success: true, editRevision: NEXT_REVISION }));
            unmount();
        }
    });

    it.each(['editor', 'dialog'])('releases the %s save button when an error body stalls', async (entry) => {
        let signal;
        let body;
        installDefaultFetch([{
            method: 'GET', match: '/api/v1/profile?name=Daily%20Drive',
            respond: jsonResponse(savedProfileBody({ name: 'Daily Drive', settings: { xBand: true } }))
        }, {
            method: 'POST', match: '/api/v1/profile',
            respond: ({ init }) => {
                signal = init.signal;
                return new Response(new ReadableStream({
                    start(controller) {
                        body = controller;
                        controller.enqueue(new TextEncoder().encode('Incomplete error'));
                        signal.addEventListener('abort', () => {
                            controller.error(new DOMException('Aborted', 'AbortError'));
                        }, { once: true });
                    }
                }), { status: 503 });
            }
        }]);
        const { unmount } = render(Page);
        try {
            const row = (await screen.findByText('Daily Drive')).closest('.surface-panel');
            let save;
            if (entry === 'editor') {
                await fireEvent.click(within(row).getByRole('button', { name: /^edit$/i }));
                await screen.findByText('Editing profile: Daily Drive');
                save = screen.getByRole('button', { name: /^save profile$/i });
            } else {
                await fireEvent.click(screen.getByRole('button', { name: /new profile/i }));
                await fireEvent.click(screen.getByRole('button', { name: /save as profile/i }));
                const modal = (await screen.findByText('Save Profile')).closest('.modal-box');
                await fireEvent.input(screen.getByLabelText('Profile Name'), {
                    target: { value: 'Timeout Profile' }
                });
                save = within(modal).getByRole('button', { name: /^save$/i });
            }
            vi.useFakeTimers();
            await fireEvent.click(save);
            await vi.advanceTimersByTimeAsync(0);
            expect(save).toBeDisabled();
            await vi.advanceTimersByTimeAsync(5000);
            expect(signal.aborted).toBe(true);
            await waitFor(() => {
                if (entry === 'editor') {
                    expect(screen.getByText(/The save result is unknown/)).toBeInTheDocument();
                    expect(save).toBeDisabled();
                    expect(screen.getByRole('button', { name: 'Reopen saved profile' })).toBeEnabled();
                } else {
                    expect(screen.getByText('Connection error')).toBeInTheDocument();
                    expect(save).toBeEnabled();
                }
            });
        } finally {
            body?.error(new Error('Test finished'));
            vi.useRealTimers();
            unmount();
        }
    });

    it('surfaces profile load failures without breaking the route', async () => {
        installFetchMock(
            [
                {
                    method: 'GET',
                    match: '/api/v1/profiles',
                    respond: () => Promise.reject(new Error('offline'))
                }
            ],
            jsonResponse({})
        );
        const { unmount } = render(Page);

        await screen.findByText('V1 Profiles');
        await screen.findByText('Failed to load profiles');
        unmount();
    });

    it('opens and closes the save profile dialog', async () => {
        installDefaultFetch();
        const { unmount } = render(Page);

        await screen.findByText('V1 Profiles');
        await fireEvent.click(screen.getByRole('button', { name: /new profile/i }));
        await fireEvent.click(screen.getByRole('button', { name: /save as profile/i }));

        const dialogTitle = await screen.findByText('Save Profile');
        const modal = dialogTitle.closest('.modal-box');
        await fireEvent.click(within(modal).getByRole('button', { name: /cancel/i }));
        await waitFor(() => {
            expect(screen.queryByText('Save Profile')).toBeNull();
        });

        unmount();
    });

    it('saves a profile successfully from the save dialog', async () => {
        const fetchMock = installDefaultFetch([
            {
                method: 'GET',
                match: '/api/v1/profiles',
                respond: jsonResponse(profileCatalog([{ name: 'Existing Profile' }]))
            },
            { method: 'POST', match: '/api/v1/profile', respond: jsonResponse({ success: true }) }
        ]);
        const { unmount } = render(Page);

        await screen.findByText('V1 Profiles');
        await fireEvent.click(screen.getByRole('button', { name: /new profile/i }));
        await fireEvent.click(screen.getByRole('button', { name: /save as profile/i }));
        const dialogTitle = await screen.findByText('Save Profile');
        const modal = dialogTitle.closest('.modal-box');
        await fireEvent.input(screen.getByLabelText('Profile Name'), {
            target: { value: 'Bench Profile' }
        });
        await fireEvent.click(within(modal).getByRole('button', { name: /^Save$/i }));

        await screen.findByText('Profile "Bench Profile" saved');
        expect(
            fetchMock.mock.calls.some(
                ([url, init]) => url === '/api/v1/profile' && init?.method === 'POST'
            )
        ).toBe(true);
        unmount();
    });

    it.each(['new', 'captured'])('can apply a %s profile immediately after saving it', async (source) => {
        const fetchMock = installDefaultFetch([{
            method: 'POST', match: '/api/v1/apply',
            respond: jsonResponse({
                success: true, queued: true, operationId: 42,
                state: 'pending_normal_boot', rebooting: true, target: 'normal'
            }, 202)
        }]);
        const { unmount } = render(Page);
        await screen.findByText('Previous boot · not live');
        await fireEvent.click(screen.getByRole('button', {
            name: source === 'new' ? /^new profile$/i : /start draft from captured settings/i
        }));
        await fireEvent.click(screen.getByRole('button', { name: /save as profile/i }));
        const modal = (await screen.findByText('Save Profile')).closest('.modal-box');
        await fireEvent.input(screen.getByLabelText('Profile Name'), { target: { value: 'Ready Trip' } });
        await fireEvent.click(within(modal).getByRole('button', { name: /^save$/i }));

        await screen.findByText('Profile "Ready Trip" saved');
        expect(screen.getByText('Profile: Ready Trip')).toBeInTheDocument();
        expect(screen.getByText('Selected: Ready Trip')).toBeInTheDocument();
        expect(screen.queryByText('Creating new offline profile')).not.toBeInTheDocument();
        await fireEvent.click(screen.getByRole('button', { name: /apply saved profile to v1/i }));
        await screen.findByText(/queued as operation 42/i);
        const applyCall = fetchMock.mock.calls.find(([url, init]) =>
            url === '/api/v1/apply' && init?.method === 'POST');
        expect(applyCall[1].body.get('profile')).toBe('Ready Trip');
        expect(applyCall[1].body.get('address')).toBe('AA:BB:CC:DD:EE:FF');
        expect(fetchMock.mock.calls.some(([url]) => url === '/api/v1/profile?name=Ready%20Trip')).toBe(false);
        unmount();
    });

    it('gives a new save its name without discarding edits made while it was pending', async () => {
        const pending = [];
        const submitted = [];
        installDefaultFetch([{
            method: 'POST', match: '/api/v1/profile',
            respond: ({ init }) => {
                submitted.push(JSON.parse(init.body));
                return new Promise((resolve) => pending.push(resolve));
            }
        }]);
        const { unmount } = render(Page);
        try {
            await fireEvent.click(await screen.findByRole('button', { name: /^new profile$/i }));
            await fireEvent.click(screen.getByRole('button', { name: /save as profile/i }));
            const modal = (await screen.findByText('Save Profile')).closest('.modal-box');
            await fireEvent.input(screen.getByLabelText('Profile Name'), { target: { value: 'New Trip' } });
            await fireEvent.click(within(modal).getByRole('button', { name: /^save$/i }));
            await waitFor(() => expect(pending).toHaveLength(1));
            await fireEvent.click(within(modal).getByRole('button', { name: /^cancel$/i }));
            await fireEvent.click(screen.getByLabelText('X Band'));
            await fireEvent.change(screen.getByLabelText('Detector lights'), { target: { value: 'dark' } });
            await fireEvent.input(screen.getByLabelText('Description'), { target: { value: 'Still editing' } });
            pending[0](jsonResponse({ success: true, editRevision: NEXT_REVISION }));

            await screen.findByText('Profile "New Trip" saved');
            expect(screen.getByText('Editing profile: New Trip')).toBeInTheDocument();
            expect(screen.getByLabelText('X Band')).not.toBeChecked();
            expect(screen.getByLabelText('Detector lights')).toHaveValue('dark');
            expect(screen.getByLabelText('Description')).toHaveValue('Still editing');
            expect(submitted[0].settings.xBand).toBe(true);
            expect(submitted[0].detector.display).toBe('unchanged');
            expect(submitted[0].editRevision).toBeUndefined();
            await fireEvent.click(screen.getByRole('button', { name: /^save profile$/i }));
            await waitFor(() => expect(pending).toHaveLength(2));
            expect(submitted[1]).toMatchObject({
                name: 'New Trip', description: 'Still editing', editRevision: NEXT_REVISION,
                settings: { xBand: false },
                detector: { display: 'off', bluetoothLed: 'off' }
            });
            pending[1](jsonResponse({ success: true, editRevision: '0123456789abcde1' }));
        } finally {
            for (const resolve of pending) resolve(jsonResponse({ success: true }));
            unmount();
        }
    });

    it('does not replace another selected editor when a new profile save finishes', async () => {
        let finishSave;
        installDefaultFetch([{
            method: 'POST', match: '/api/v1/profile',
            respond: () => new Promise((resolve) => { finishSave = resolve; })
        }, {
            method: 'GET', match: '/api/v1/profile?name=Daily%20Drive',
            respond: jsonResponse(savedProfileBody({ name: 'Daily Drive', settings: { xBand: true } }))
        }]);
        const { unmount } = render(Page);
        try {
            await screen.findByText('Daily Drive');
            await fireEvent.click(screen.getByRole('button', { name: /^new profile$/i }));
            await fireEvent.click(screen.getByRole('button', { name: /save as profile/i }));
            const modal = (await screen.findByText('Save Profile')).closest('.modal-box');
            await fireEvent.input(screen.getByLabelText('Profile Name'), { target: { value: 'Earlier draft' } });
            await fireEvent.click(within(modal).getByRole('button', { name: /^save$/i }));
            await waitFor(() => expect(finishSave).toBeTypeOf('function'));
            await fireEvent.click(within(modal).getByRole('button', { name: /^cancel$/i }));
            await fireEvent.click(screen.getByText(/Browse saved profiles/));
            const row = screen.getByText('Daily Drive').closest('.surface-panel');
            await fireEvent.click(within(row).getByRole('button', { name: /^edit$/i }));
            await screen.findByText('Editing profile: Daily Drive');
            await fireEvent.input(screen.getByLabelText('Description'), { target: { value: 'Different draft' } });
            finishSave(jsonResponse({ success: true }));

            await screen.findByText('Profile "Earlier draft" saved');
            expect(screen.getByText('Editing profile: Daily Drive')).toBeInTheDocument();
            expect(screen.getByLabelText('Description')).toHaveValue('Different draft');
            expect(screen.getByText('Earlier draft')).toBeInTheDocument();
        } finally {
            finishSave?.(jsonResponse({ success: true }));
            unmount();
        }
    });

    it('preserves newer name and description edits in a pending save dialog', async () => {
        let finishSave;
        installDefaultFetch([{
            method: 'POST', match: '/api/v1/profile',
            respond: () => new Promise((resolve) => { finishSave = resolve; })
        }]);
        const { unmount } = render(Page);
        try {
            await fireEvent.click(await screen.findByRole('button', { name: /^new profile$/i }));
            await fireEvent.click(screen.getByRole('button', { name: /save as profile/i }));
            const modal = (await screen.findByText('Save Profile')).closest('.modal-box');
            await fireEvent.input(screen.getByLabelText('Profile Name'), { target: { value: 'First name' } });
            await fireEvent.click(within(modal).getByRole('button', { name: /^save$/i }));
            await waitFor(() => expect(finishSave).toBeTypeOf('function'));
            await fireEvent.input(screen.getByLabelText('Profile Name'), { target: { value: 'Next name' } });
            await fireEvent.input(screen.getByLabelText('Description (optional)'), { target: { value: 'Next description' } });
            finishSave(jsonResponse({ success: true }));

            await screen.findByText('Profile "First name" saved');
            expect(screen.getByLabelText('Profile Name')).toHaveValue('Next name');
            expect(screen.getByLabelText('Description (optional)')).toHaveValue('Next description');
            expect(within(modal).getByRole('button', { name: /^save$/i })).toBeEnabled();
        } finally {
            finishSave?.(jsonResponse({ success: true }));
            unmount();
        }
    });

    it('enforces the firmware 64-byte UTF-8 name limit', async () => {
        const fetchMock = installDefaultFetch([
            { method: 'POST', match: '/api/v1/profile', respond: jsonResponse({ success: true }) }
        ]);
        const { unmount } = render(Page);

        await screen.findByText('V1 Profiles');
        await fireEvent.click(screen.getByRole('button', { name: /new profile/i }));
        await fireEvent.click(screen.getByRole('button', { name: /save as profile/i }));
        const modal = (await screen.findByText('Save Profile')).closest('.modal-box');
        await fireEvent.input(screen.getByLabelText('Profile Name'), {
            target: { value: 'é'.repeat(33) }
        });
        await fireEvent.click(within(modal).getByRole('button', { name: /^Save$/i }));
        await screen.findByText('Profile name exceeds 64 UTF-8 bytes');
        expect(fetchMock.mock.calls.some(([url, init]) => url === '/api/v1/profile' && init?.method === 'POST'))
            .toBe(false);

        await fireEvent.input(screen.getByLabelText('Profile Name'), {
            target: { value: 'é'.repeat(32) }
        });
        await fireEvent.click(within(modal).getByRole('button', { name: /^Save$/i }));
        await screen.findByText(`Profile "${'é'.repeat(32)}" saved`);
        unmount();
    });

    it('uses firmware ASCII-only case folding for collision checks', async () => {
        const fetchMock = installDefaultFetch([
            {
                method: 'GET',
                match: '/api/v1/profiles',
                respond: jsonResponse(profileCatalog([{ name: 'É', description: '' }]))
            },
            { method: 'POST', match: '/api/v1/profile', respond: jsonResponse({ success: true }) }
        ]);
        const { unmount } = render(Page);

        await screen.findByText('É');
        await fireEvent.click(screen.getByRole('button', { name: /new profile/i }));
        await fireEvent.click(screen.getByRole('button', { name: /save as profile/i }));
        const modal = (await screen.findByText('Save Profile')).closest('.modal-box');
        await fireEvent.input(screen.getByLabelText('Profile Name'), { target: { value: 'é' } });
        await fireEvent.click(within(modal).getByRole('button', { name: /^Save$/i }));

        await screen.findByText('Profile "é" saved');
        expect(fetchMock.mock.calls.some(([url, init]) => url === '/api/v1/profile' && init?.method === 'POST'))
            .toBe(true);
        unmount();
    });

    it('creates and saves a V1 profile while disconnected', async () => {
        let savedPayload;
        const fetchMock = installDefaultFetch([
            {
                method: 'GET',
                match: '/api/v1/profiles',
                respond: () =>
                    jsonResponse(profileCatalog(savedPayload ? [{ name: savedPayload.name }] : []))
            },
            {
                method: 'POST',
                match: '/api/v1/profile',
                respond: ({ init }) => {
                    savedPayload = JSON.parse(init.body);
                    return jsonResponse({ success: true });
                }
            }
        ]);
        const { unmount } = render(Page);

        await screen.findByRole('link', { name: 'Assign profiles to Auto-Push' });
        await fireEvent.click(screen.getByRole('button', { name: /new profile/i }));
        await screen.findByText('Creating new offline profile');

        const xBand = screen.getByLabelText('X Band');
        expect(xBand).toBeChecked();
        expect(screen.getByLabelText('Mute-to-Muted Volume')).toBeChecked();
        await fireEvent.click(screen.getByRole('button', { name: /^Muting/ }));
        const autoMute = screen.getByLabelText('X, K, Ku Automute');
        expect(within(autoMute).getByRole('option', { name: 'On' })).toHaveValue('2');
        expect(within(autoMute).getByRole('option', { name: 'Advanced' })).toHaveValue('1');
        await fireEvent.change(autoMute, { target: { value: '2' } });
        await fireEvent.click(xBand);
        await fireEvent.click(screen.getByRole('button', { name: /^Photo radar/ }));
        await fireEvent.click(screen.getByLabelText('DriveSafe™ 3D'));
        await fireEvent.click(screen.getByLabelText('DriveSafe™ 3DHD'));
        await fireEvent.click(screen.getByLabelText('Ekin'));
        await fireEvent.click(screen.getByLabelText('Gatso RT4'));
        await fireEvent.click(screen.getByLabelText('Intersection Management Filter'));
        await screen.findByText(
            'Intersection Management suppresses DriveSafe 3D, DriveSafe 3DHD, and Ekin alerts while enabled. Those saved settings are not changed.'
        );
        expect(screen.getByLabelText('DriveSafe™ 3D')).toBeChecked();
        expect(screen.getByLabelText('DriveSafe™ 3DHD')).toBeChecked();
        expect(screen.getByLabelText('Ekin')).toBeChecked();
        await fireEvent.click(screen.getByRole('button', { name: /save as profile/i }));

        const dialogTitle = await screen.findByText('Save Profile');
        const modal = dialogTitle.closest('.modal-box');
        await fireEvent.input(screen.getByLabelText('Profile Name'), {
            target: { value: 'Offline Profile' }
        });
        await fireEvent.click(within(modal).getByRole('button', { name: /^Save$/i }));

        await screen.findByText('Profile "Offline Profile" saved');
        expect(
            fetchMock.mock.calls.some(
                ([url, init]) => url === '/api/v1/profile' && init?.method === 'POST'
            )
        ).toBe(true);
        expect(savedPayload.name).toBe('Offline Profile');
        expect(savedPayload.settings.xBand).toBe(false);
        expect(savedPayload.settings.kBand).toBe(true);
        expect(savedPayload.settings.muteToMuteVolume).toBe(true);
        expect(savedPayload.settings.autoMute).toBe(2);
        expect(savedPayload.settings.kaSensitivity).toBe(3);
        expect(savedPayload.settings.driveSafe3D).toBe(true);
        expect(savedPayload.settings.driveSafe3DHD).toBe(true);
        expect(savedPayload.settings.ekin).toBe(true);
        expect(savedPayload.settings.gatsoRT4).toBe(true);
        expect(savedPayload.settings.photoIntersectionFilter).toBe(true);
        expect(savedPayload.detector.customFrequencies).toEqual({
            policy: 'value',
            definitions: [
                { index: 0, lowerMHz: 23910, upperMHz: 24250 },
                { index: 1, lowerMHz: 33400, upperMHz: 36002 }
            ]
        });
        unmount();
    });

    it('puts everyday choices before grouped detection settings without dropping extra controls', async () => {
        installDefaultFetch();
        const { unmount } = render(Page);

        await fireEvent.click(await screen.findByRole('button', { name: /new profile/i }));
        const editor = (await screen.findByText('Creating new offline profile')).closest('.surface-card');
        const sectionNames = [...editor.querySelectorAll('summary')]
            .map((summary) => summary.textContent.trim());

        expect(sectionNames).toEqual([
            'Detection bands & sensitivity',
            'Muting behavior',
            'Photo Radar',
            'Filtering & startup',
            'Custom Frequencies',
            'Feature availability',
            'Reset this draft'
        ]);
        expect(within(editor).getByLabelText('Detector lights').closest('details')).toBeNull();
        expect(within(editor).getByLabelText('Operating mode').closest('details')).toBeNull();
        expect(within(editor).getByLabelText('Detector volume').closest('details')).toBeNull();
        expect(within(screen.getByText('Detection bands & sensitivity').closest('details')).getByLabelText('Ku Band'))
            .toBeInTheDocument();
        const photo = screen.getByText('Photo Radar').closest('details');
        expect(within(photo).getByLabelText('DriveSafe™ 3D')).toBeInTheDocument();
        expect(within(photo).getByLabelText('Ekin')).toBeInTheDocument();

        unmount();
    });

    it('keeps the custom-frequency enable and authored ranges together while disabled', async () => {
        installDefaultFetch();
        const { unmount } = render(Page);

        await fireEvent.click(await screen.findByRole('button', { name: /new profile/i }));
        await fireEvent.click(screen.getByRole('button', { name: /^Frequency ranges/ }));
        const custom = screen.getByText('Custom Frequencies').closest('details');
        await fireEvent.click(custom.querySelector('summary'));

        const enabled = within(custom).getByLabelText('Enable Custom Frequencies');
        const kLower = within(custom).getByLabelText('Custom 0 lower MHz');
        const kaLower = within(custom).getByLabelText('Custom 1 lower MHz');
        expect(enabled).not.toBeChecked();
        expect(kLower).toHaveValue(23910);
        expect(kaLower).toHaveValue(33400);
        expect(kLower).toBeEnabled();
        expect(kaLower).toBeEnabled();

        await fireEvent.click(enabled);
        await fireEvent.click(enabled);
        expect(enabled).not.toBeChecked();
        expect(kLower).toHaveValue(23910);
        expect(kaLower).toHaveValue(33400);

        unmount();
    });

    it('keeps unsupported SAVVY controls separate from the In-the-Box group', async () => {
        installDefaultFetch();
        const { unmount } = render(Page);

        await fireEvent.click(await screen.findByRole('button', { name: /new profile/i }));
        const availability = screen.getByText('Feature availability').closest('details');
        await fireEvent.click(availability.querySelector('summary'));

        expect(within(availability).getByText(/Accessory controls are not currently supported/i))
            .toBeInTheDocument();
        expect(within(availability).queryByText(/In-the-Box/)).not.toBeInTheDocument();
        expect(screen.getByRole('button', { name: /^In-the-Box/ })).toBeInTheDocument();
        expect(availability.querySelector('input, select, button'))
            .toBeNull();

        unmount();
    });

    it('does not present the per-slot persistence overlay as Valentine profile Alert Persistence', async () => {
        installDefaultFetch();
        const { unmount } = render(Page);

        await fireEvent.click(await screen.findByRole('button', { name: /new profile/i }));
        const availability = screen.getByText('Feature availability').closest('details');
        await fireEvent.click(availability.querySelector('summary'));

        expect(within(availability).getByText(/Detector-native alert persistence is not currently configurable here/i))
            .toBeInTheDocument();
        expect(within(availability).getByRole('link', { name: 'Auto-Push' })).toHaveAttribute('href', '/autopush');
        expect(within(availability.closest('.surface-card')).queryByRole('checkbox', { name: /Alert Persistence/i }))
            .not.toBeInTheDocument();

        unmount();
    });

    it.each([
        {
            label: 'K-only',
            removeIndex: 1,
            relinquishedBand: 'Ka',
            expectedDefinition: { index: 0, lowerMHz: 23910, upperMHz: 24250 }
        },
        {
            label: 'Ka-only',
            removeIndex: 0,
            relinquishedBand: 'K',
            expectedDefinition: { index: 0, lowerMHz: 33400, upperMHz: 36002 }
        }
    ])('saves a $label authored set and takes the other band from the fresh DUT table', async ({
        label, removeIndex, relinquishedBand, expectedDefinition
    }) => {
        let savedPayload;
        installDefaultFetch([{
            method: 'POST', match: '/api/v1/profile', respond: ({ init }) => {
                savedPayload = JSON.parse(init.body);
                return jsonResponse({ success: true });
            }
        }]);
        const { unmount } = render(Page);

        await fireEvent.click(await screen.findByRole('button', { name: /new profile/i }));
        await fireEvent.click(screen.getByRole('button', { name: /^Frequency ranges/ }));
        const custom = screen.getByText('Custom Frequencies').closest('details');
        const remove = within(custom).getByRole('button', {
            name: new RegExp(`remove custom frequency ${removeIndex} and relinquish ${relinquishedBand} ownership`, 'i')
        });
        await fireEvent.click(remove);
        expect(within(custom).getByText('Keep detector ranges')).toBeInTheDocument();
        expect(within(custom).getByText('Use profile ranges')).toBeInTheDocument();

        await fireEvent.click(screen.getByRole('button', { name: /save as profile/i }));
        const modal = (await screen.findByText('Save Profile')).closest('.modal-box');
        await fireEvent.input(screen.getByLabelText('Profile Name'), {
            target: { value: `${label} frequencies` }
        });
        await fireEvent.click(within(modal).getByRole('button', { name: /^save$/i }));

        await screen.findByText(`Profile "${label} frequencies" saved`);
        expect(savedPayload.detector.customFrequencies).toEqual({
            policy: 'value',
            definitions: [expectedDefinition]
        });
        unmount();
    });

    it('blocks enabling Custom Frequencies when the profile owns no ranges', async () => {
        const fetchMock = installDefaultFetch();
        const { unmount } = render(Page);

        await fireEvent.click(await screen.findByRole('button', { name: /new profile/i }));
        await fireEvent.click(screen.getByRole('button', { name: /^Frequency ranges/ }));
        const custom = screen.getByText('Custom Frequencies').closest('details');
        await fireEvent.click(within(custom).getByRole('button', { name: /remove custom frequency 1/i }));
        await fireEvent.click(within(custom).getByRole('button', { name: /remove custom frequency 0/i }));
        expect(within(custom).getAllByText('Keep detector ranges')).toHaveLength(2);

        await fireEvent.click(within(custom).getByLabelText('Enable Custom Frequencies'));
        expect(await within(custom).findByText(
            'To enable custom-frequency detection, choose profile ranges and add at least one K or Ka range.'
        )).toBeInTheDocument();

        await fireEvent.click(screen.getByRole('button', { name: /save as profile/i }));
        const modal = (await screen.findByText('Save Profile')).closest('.modal-box');
        await fireEvent.input(screen.getByLabelText('Profile Name'), { target: { value: 'No ranges' } });
        await fireEvent.click(within(modal).getByRole('button', { name: /^save$/i }));
        expect(fetchMock.mock.calls.some(([url, init]) =>
            url === '/api/v1/profile' && init?.method === 'POST')).toBe(false);
        unmount();
    });

    it.each([false, true])('validates range ownership for a lights-only profile (authored: %s)', async (authored) => {
        const fetchMock = installDefaultFetch([{
            method: 'GET', match: '/api/v1/profile?name=Daily%20Drive',
            respond: jsonResponse(savedProfileBody({
                name: 'Daily Drive', settings: { xBand: true, customFreqs: true },
                detector: {
                    userSettings: 'unchanged', display: 'unchanged', bluetoothLed: 'unchanged',
                    mode: { policy: 'unchanged' }, volume: { policy: 'unchanged' },
                    customFrequencies: authored ? {
                        policy: 'value', definitions: [{ index: 0, lowerMHz: 25000, upperMHz: 26000 }]
                    } : { policy: 'unchanged' }
                }
            }))
        }]);
        const { unmount } = render(Page);
        const row = (await screen.findByText('Daily Drive')).closest('.surface-panel');
        await fireEvent.click(within(row).getByRole('button', { name: /^edit$/i }));
        await screen.findByText('Editing profile: Daily Drive');
        await fireEvent.change(screen.getByLabelText('Detector lights'), { target: { value: 'dark' } });
        await fireEvent.click(screen.getByRole('button', { name: /^save profile$/i }));

        if (authored) {
            await screen.findAllByText('Every range must fit inside the published Gen2 K or Ka sweep section.');
            expect(fetchMock.mock.calls.some(([url, init]) =>
                url === '/api/v1/profile' && init?.method === 'POST')).toBe(false);
        } else {
            await screen.findByText('Profile "Daily Drive" saved');
            const call = fetchMock.mock.calls.find(([url, init]) =>
                url === '/api/v1/profile' && init?.method === 'POST');
            expect(JSON.parse(call[1].body)).toMatchObject({
                settings: { customFreqs: true },
                detector: {
                    userSettings: 'unchanged', display: 'off', bluetoothLed: 'off',
                    customFrequencies: { policy: 'unchanged' }
                }
            });
        }
        unmount();
    });

    it.each([
        ['crosses the K/Ka gap', 29900, 30100],
        ['sits above the published K section', 25000, 26000],
        ['sits below the published Ka section', 30000, 30100]
    ])('rejects a range that %s before ownership inference', async (_, lowerMHz, upperMHz) => {
        const fetchMock = installDefaultFetch();
        const { unmount } = render(Page);

        await fireEvent.click(await screen.findByRole('button', { name: /new profile/i }));
        await fireEvent.click(screen.getByRole('button', { name: /^Frequency ranges/ }));
        const custom = screen.getByText('Custom Frequencies').closest('details');
        await fireEvent.input(within(custom).getByLabelText('Custom 0 lower MHz'), {
            target: { value: String(lowerMHz) }
        });
        await fireEvent.input(within(custom).getByLabelText('Custom 0 upper MHz'), {
            target: { value: String(upperMHz) }
        });

        expect(await within(custom).findByText(
            'Every range must fit inside the published Gen2 K or Ka sweep section.'
        )).toBeInTheDocument();
        expect(within(custom).getByText('Invalid')).toBeInTheDocument();

        await fireEvent.click(screen.getByRole('button', { name: /save as profile/i }));
        const modal = (await screen.findByText('Save Profile')).closest('.modal-box');
        await fireEvent.input(screen.getByLabelText('Profile Name'), { target: { value: 'Crossed range' } });
        await fireEvent.click(within(modal).getByRole('button', { name: /^save$/i }));
        expect(fetchMock.mock.calls.some(([url, init]) =>
            url === '/api/v1/profile' && init?.method === 'POST')).toBe(false);
        unmount();
    });

    it('uses the confirmed save to update a catalog that was initially stale', async () => {
        installDefaultFetch([
            { method: 'GET', match: '/api/v1/profiles', respond: jsonResponse(profileCatalog([])) },
            { method: 'POST', match: '/api/v1/profile', respond: jsonResponse({ success: true }) }
        ]);
        const { unmount } = render(Page);

        await fireEvent.click(await screen.findByRole('button', { name: /new profile/i }));
        await fireEvent.click(screen.getByRole('button', { name: /save as profile/i }));
        const modal = (await screen.findByText('Save Profile')).closest('.modal-box');
        await fireEvent.input(screen.getByLabelText('Profile Name'), {
            target: { value: 'Unconfirmed' }
        });
        await fireEvent.click(within(modal).getByRole('button', { name: /^Save$/i }));

        await screen.findByText('Profile "Unconfirmed" saved');
        expect(screen.getByText('Unconfirmed')).toBeInTheDocument();
        unmount();
    });

    it('offers only maintenance-reachable authoring actions', async () => {
        const fetchMock = installDefaultFetch();
        const { unmount } = render(Page);

        await screen.findByRole('link', { name: 'Assign profiles to Auto-Push' });
        expect(screen.queryByRole('button', { name: /pull from v1/i })).not.toBeInTheDocument();
        expect(screen.queryByRole('button', { name: /^push$/i })).not.toBeInTheDocument();
        expect(screen.getByText(/Uses the saved profile on the captured V1 and checks the result/i)).toBeInTheDocument();

        await fireEvent.click(screen.getByRole('button', { name: /new profile/i }));
        await screen.findByText('Creating new offline profile');
        expect(screen.queryByRole('button', { name: /push to v1/i })).not.toBeInTheDocument();
        expect(fetchMock.mock.calls.some(([url]) => url === '/api/v1/current')).toBe(false);
        expect(fetchMock.mock.calls.some(([url]) => url === '/api/v1/snapshot')).toBe(true);
        expect(fetchMock.mock.calls.some(([url]) => url === '/api/v1/pull')).toBe(false);
        expect(fetchMock.mock.calls.some(([url]) => url === '/api/v1/push')).toBe(false);

        unmount();
    });

    it('treats a non-string detector address as a missing capture', async () => {
        installDefaultFetch(previewResponses({ snapshot: { ...previewCapture, address: [previewCapture.address] } }));
        const { unmount } = render(Page);
        try {
            await screen.findByText(/No detector settings have been captured yet/);
        } finally { unmount(); }
    });

    it('queues the saved profile for the exact captured detector and retains its operation id', async () => {
        let submitted;
        const fetchMock = installDefaultFetch([
            ...previewResponses({ detector: {
                customFrequencies: { policy: 'value', definitions: [kaRange] },
                volume: { policy: 'saved', main: 7, muted: 2 }
            } }),
            {
                method: 'POST', match: '/api/v1/apply', respond: ({ init }) => {
                    submitted = init;
                    return jsonResponse({
                        success: true, queued: true, operationId: 42,
                        state: 'pending_normal_boot', rebooting: true, target: 'normal'
                    }, 202);
                }
            }
        ]);
        const { unmount } = render(Page);
        const preview = await openApplyPreview();
        const kaOutcome = await preview.findByText('Replace with 33800–33900 MHz from the saved profile.');
        expect(within(kaOutcome.parentElement).getByText('Ka ranges')).toBeVisible();
        const kOutcome = preview.getByText('Keep the detector’s existing ranges.');
        expect(within(kOutcome.parentElement).getByText('K ranges')).toBeVisible();
        expect(preview.getByText('Set scanning to off.')).toBeVisible();
        await fireEvent.change(screen.getByLabelText('Detector volume'), { target: { value: 'temporary' } });
        await fireEvent.input(screen.getByLabelText('Main volume (0–9)'), { target: { value: '3' } });
        expect(preview.getByText('Set and save main 7, muted 2 on the V1.')).toBeVisible();
        expect(preview.getByText(/Unsaved edits are excluded/)).toBeVisible();
        expect(preview.getByText(/Current detector settings may differ/)).toBeVisible();
        expect(fetchMock.mock.calls.filter(([, init]) => init?.method === 'POST')).toHaveLength(0);
        await fireEvent.click(screen.getByRole('button', {
            name: /apply saved profile to v1/i
        }));

        await screen.findByText(/queued as operation 42/i);
        expect(submitted.body).toBeInstanceOf(URLSearchParams);
        expect(submitted.body.get('profile')).toBe('Daily Drive');
        expect(submitted.body.get('address')).toBe('AA:BB:CC:DD:EE:FF');
        expect(submitted.headers['X-V1Simple-Request']).toBe('maintenance-ui');
        expect(window.localStorage.getItem('v1simple.detectorSettingsOperationId')).toBe('42');
        expect(fetchMock).toHaveBeenCalled();
        unmount();
    });

    it.each([
        {
            title: 'recognizes already-matching sweep slots',
            detector: {
                userSettings: 'unchanged', customFrequencies: { policy: 'value', definitions: [kaRange] }
            },
            snapshot: { ...previewCapture, observations: { ...previewCapture.observations,
                customFrequencies: matchingSweepCapture
            } },
            expected: ['33800–33900 MHz already matches the captured sweep table.']
        },
        {
            title: 'recognizes already-matching current and saved volume',
            detector: { volume: { policy: 'saved', main: 7, muted: 2, feedback: 'none' } },
            snapshot: { ...previewCapture, observations: { ...previewCapture.observations,
                savedVolume: { available: true, main: 7, muted: 2 }
            } },
            expected: ['Current and saved volume already match the profile (main 7, muted 2).']
        },
        {
            title: 'requires a fresh user-settings read for a sweeps-only profile with missing bytes',
            detector: { userSettings: 'unchanged', customFrequencies: { policy: 'value', definitions: [kaRange] } },
            snapshot: { ...previewCapture, settings: undefined, observations: { ...previewCapture.observations,
                userBytes: { available: false }, customFrequencies: matchingSweepCapture
            } },
            expected: ['The capture is missing user settings. Apply must read them before it can apply custom ranges.']
        },
        {
            title: 'preserves an unowned K slot when the saved Ka slot is occupied',
            detector: { userSettings: 'unchanged', customFrequencies: { policy: 'value', definitions: [kaRange] } },
            snapshot: { ...previewCapture, observations: { ...previewCapture.observations,
                customFrequencies: { ...matchingSweepCapture, effectiveDefinitions: [
                    { index: 0, lowerMHz: 23910, upperMHz: 24250 }, { ...kaRange, index: 1 }
                ] }
            } },
            expected: ['33800–33900 MHz already matches the captured sweep table.']
        },
        {
            title: 'predicts a slot move and an always-feedback command despite matching numeric values',
            detector: { userSettings: 'unchanged',
                customFrequencies: { policy: 'value', definitions: [
                    { index: 0, lowerMHz: 0, upperMHz: 0 }, { ...kaRange, index: 1 }
                ] },
                volume: { policy: 'saved', main: 7, muted: 2, feedback: 'always' }
            },
            snapshot: { ...previewCapture, observations: { ...previewCapture.observations,
                customFrequencies: { ...matchingSweepCapture, maxIndex: 2, effectiveDefinitions: [
                    kaRange, { index: 1, lowerMHz: 0, upperMHz: 0 }, { index: 2, lowerMHz: 23910, upperMHz: 24250 }
                ] },
                savedVolume: { available: true, main: 7, muted: 2 }
            } },
            expected: ['Replace with 33800–33900 MHz from the saved profile.', 'Set and save main 7, muted 2 on the V1.']
        },
        {
            title: 'keeps both ranges and the scan setting with empty ranges and temporary volume',
            detector: { userSettings: 'unchanged', volume: { policy: 'temporary', main: 3, muted: 1 } },
            expected: [
                'Keep the detector’s scanning setting.',
                'Temporarily set main 3, muted 1. Restore the saved levels when Bluetooth disconnects.'
            ],
            kept: 2
        },
        {
            title: 'keeps the legacy sweep setup when scanning is already on with matching coverage',
            settings: { customFreqs: true },
            detector: {},
            snapshot: { ...previewCapture, settings: { ...previewCapture.settings, customFreqs: true } },
            expected: ['Keep scanning on if the detector already has the same region and K/Ka coverage with scanning on.'],
            kept: 2
        },
        {
            title: 'uses the new region defaults for the unowned band before enabling scanning',
            settings: { euro: true, customFreqs: true },
            detector: { customFrequencies: { policy: 'value', definitions: [kaRange] } },
            expected: [
                'Use the new region’s default ranges.',
                'Replace with 33800–33900 MHz from the saved profile.',
                'Changing to Euro mode resets both bands to that region’s defaults before any profile ranges are installed.',
                /Set scanning to on.*checks the new table first/,
                'Keep current and saved volume levels.'
            ]
        },
        {
            title: 'shows both bands resetting when the region changes without profile ranges',
            settings: { euro: true },
            detector: {},
            expected: ['Set scanning to off.', 'Use the new region’s default ranges.']
        },
        {
            title: 'makes a region change with enabled scanning and no ranges a conflict',
            settings: { euro: true, customFreqs: true },
            detector: {},
            expected: [/Apply would be blocked/, /requires profile ranges/],
            blocked: true
        },
        {
            title: 'makes a captured Advanced Logic conflict visible before a region reset',
            settings: { euro: true },
            detector: {},
            snapshot: { ...previewCapture, observations: { ...previewCapture.observations, mode: { available: true, value: 'L' } } },
            expected: [/requires the saved profile to choose All Bogeys or Logic/],
            blocked: true
        },
        {
            title: 'reports when kept and replacement ranges exceed the captured sweep capacity',
            detector: { customFrequencies: { policy: 'value', definitions: [
                kaRange, { index: 1, lowerMHz: 34300, upperMHz: 34400 }
            ] } },
            snapshot: { ...previewCapture, observations: { ...previewCapture.observations, customFrequencies: {
                sectionsAvailable: true, maxIndexAvailable: true, definitionsAvailable: true, maxIndex: 1,
                sections: [{ lowerMHz: 23908, upperMHz: 24252 }, { lowerMHz: 33398, upperMHz: 36002 }],
                effectiveDefinitions: [{ index: 0, lowerMHz: 23910, upperMHz: 24250 }, { ...kaRange, index: 1 }]
            } } },
            expected: [/exceed the detector’s captured sweep capacity/],
            blocked: true
        },
        {
            title: 'withholds a prediction when captured firmware is unknown',
            detector: { volume: { policy: 'saved', main: 7, muted: 2 } },
            snapshot: { ...previewCapture, firmware: { available: false }, capabilities: { versionKnown: false } },
            expected: [/Sweep and volume compatibility is unknown/],
            blocked: true
        },
        {
            title: 'reports the unsupported volume policy on firmware that can write legacy volume',
            detector: { volume: { policy: 'temporary', main: 3, muted: 1 } },
            snapshot: {
                ...previewCapture, firmware: { available: true, value: 41036 },
                capabilities: { ...previewCapture.capabilities, volumeChange: true, savedVolume: false }
            },
            expected: [/temporary or saved volume requires V1 firmware 4.1037/],
            blocked: true
        },
        {
            title: 'reports unsupported keep-current behavior separately from temporary volume',
            detector: { volume: { policy: 'temporary', main: 3, muted: 1, disconnect: 'keep_current' } },
            snapshot: {
                ...previewCapture, firmware: { available: true, value: 41037 },
                capabilities: { ...previewCapture.capabilities, keepCurrentVolumeOnDisconnect: false }
            },
            expected: [/Keeping temporary volume after Bluetooth disconnects requires V1 firmware 4.1038/],
            blocked: true
        },
        {
            title: 'identifies which observations are missing from a timed-out capture',
            detector: {
                volume: { policy: 'saved', main: 7, muted: 2 },
                customFrequencies: { policy: 'value', definitions: [kaRange] }
            },
            snapshot: {
                ...previewCapture,
                provenance: { captureTimedOut: true },
                observations: { userBytes: { available: false }, savedVolume: { available: true } }
            },
            expected: [
                /missing user settings/, /Missing from the capture: sweep sections, sweep capacity, range data/,
                /Missing from the capture: current volume\./,
                'Keep existing ranges unless the region changes.'
            ]
        }
    ])('$title in the Apply preview', async ({ expected, kept, blocked, ...fixture }) => {
        const fetchMock = installDefaultFetch(previewResponses(fixture));
        const { unmount } = render(Page);
        const preview = await openApplyPreview();
        for (const text of expected) {
            expect((await preview.findAllByText(text))[0]).toBeVisible();
        }
        if (kept) expect(preview.getAllByText('Keep the detector’s existing ranges.')).toHaveLength(kept);
        if (blocked) expect(preview.queryByText('K ranges')).not.toBeInTheDocument();
        expect(fetchMock.mock.calls.filter(([, init]) => init?.method === 'POST')).toHaveLength(0);
        unmount();
    });

    it('does not let an older poll response clobber a newly accepted profile operation', async () => {
        window.localStorage.setItem('v1simple.detectorSettingsOperationId', '41');
        let resolveOldPoll;
        installDefaultFetch([
            {
                method: 'GET', match: '/api/autopush/status?operationId=41',
                respond: () => new Promise((resolve) => { resolveOldPoll = resolve; })
            },
            {
                method: 'GET', match: '/api/v1/profile?name=Daily%20Drive',
                respond: jsonResponse(savedProfileBody({ name: 'Daily Drive', settings: { xBand: true } }))
            },
            {
                method: 'POST', match: '/api/v1/apply',
                respond: jsonResponse({
                    success: true, queued: true, operationId: 42,
                    state: 'pending_normal_boot', rebooting: true, target: 'normal'
                }, 202)
            }
        ]);
        const { unmount } = render(Page);
        const row = (await screen.findByText('Daily Drive')).closest('.surface-panel');
        await fireEvent.click(within(row).getByRole('button', { name: /^edit$/i }));
        await screen.findByText('Editing profile: Daily Drive');
        await fireEvent.click(screen.getByRole('button', {
            name: /apply saved profile to v1/i
        }));
        await screen.findByText(/queued as operation 42/i);

        resolveOldPoll(jsonResponse({
            error: 'operation_mismatch', requestedOperationId: 41, currentOperationId: 42
        }, 409));
        await Promise.resolve();
        await Promise.resolve();
        expect(window.localStorage.getItem('v1simple.detectorSettingsOperationId')).toBe('42');
        expect(screen.getByText('Detector operation 42')).toBeInTheDocument();
        expect(screen.queryByText(/Saved operation 41 does not match/i)).not.toBeInTheDocument();
        unmount();
    });

    it('resumes and renders only the exact durable terminal operation', async () => {
        window.localStorage.setItem('v1simple.detectorSettingsOperationId', '42');
        const fetchMock = installDefaultFetch([{
            method: 'GET',
            match: '/api/autopush/status?operationId=42',
            respond: jsonResponse({
                operationId: 42,
                kind: 'apply_profile',
                source: 'maintenance_ui',
                profileName: 'Daily Drive',
                targetAddress: 'AA:BB:CC:DD:EE:FF',
                returnToMaintenance: false,
                state: 'partial',
                reason: 'recapture_timed_out',
                terminal: true,
                result: 'partial',
                components: emptyOperationComponents({
                    volume: {
                        requested: true, sent: true, verified: false,
                        outcome: 'timeout', reason: 'volume_timeout'
                    }
                })
            })
        }]);
        const { unmount } = render(Page);

        await screen.findByText('Detector operation 42');
        expect(screen.getByText('apply_profile · target AA:BB:CC:DD:EE:FF · source maintenance_ui'))
            .toBeInTheDocument();
        expect(screen.getByRole('heading', { name: 'Apply not fully verified' })).toBeInTheDocument();
        expect(screen.getByText('Reading the detector settings after the operation timed out.')).toBeInTheDocument();
        const volume = screen.getByText('Detector volume').closest('.surface-panel');
        expect(within(volume).getByText('Timed out')).toBeInTheDocument();
        expect(within(volume).getByText('Confirmation of the volume setting timed out.')).toBeInTheDocument();
        expect(within(volume).getByText('Sent: Yes · Verified: No')).toBeInTheDocument();
        expect(fetchMock.mock.calls.some(([url]) =>
            url === '/api/autopush/status?operationId=42')).toBe(true);
        expect(window.localStorage.getItem('v1simple.detectorSettingsOperationId')).toBeNull();
        unmount();
    });

    it('rejects a stale operation identity instead of rendering another job', async () => {
        window.localStorage.setItem('v1simple.detectorSettingsOperationId', '42');
        installDefaultFetch([{
            method: 'GET', match: '/api/autopush/status?operationId=42',
            respond: jsonResponse({
                error: 'operation_mismatch', requestedOperationId: 42, currentOperationId: 43
            }, 409)
        }]);
        const { unmount } = render(Page);
        await screen.findByText(/does not match the detector's current operation/i);
        expect(screen.queryByLabelText('Detector operation status')).not.toBeInTheDocument();
        expect(window.localStorage.getItem('v1simple.detectorSettingsOperationId')).toBeNull();
        unmount();
    });

    it('rejects malformed component truth instead of rendering false success', async () => {
        window.localStorage.setItem('v1simple.detectorSettingsOperationId', '42');
        installDefaultFetch([{
            method: 'GET', match: '/api/autopush/status?operationId=42',
            respond: jsonResponse({
                operationId: 42, kind: 'apply_profile', source: 'maintenance_ui',
                profileName: 'Daily Drive', targetAddress: 'AA:BB:CC:DD:EE:FF',
                returnToMaintenance: false, state: 'succeeded', reason: 'none',
                terminal: true, result: 'succeeded',
                components: emptyOperationComponents({ volume: {
                    requested: true, sent: 'yes', verified: true,
                    outcome: 'verified', reason: 'none'
                } })
            })
        }]);
        const { unmount } = render(Page);
        await screen.findByText(/malformed or mismatched status/i);
        expect(screen.queryByLabelText('Detector operation status')).not.toBeInTheDocument();
        unmount();
    });

    it('requires explicit factory-reset text and submits the exact captured target', async () => {
        let submitted;
        installDefaultFetch([
            {
                method: 'GET', match: '/api/v1/snapshot', respond: jsonResponse({
                    address: 'AA:BB:CC:DD:EE:FF', available: true,
                    firmware: { available: true, value: 41039 },
                    capabilities: {
                        versionKnown: true, gen2: true,
                        detectorFactoryResetWorkflowAvailable: true,
                        supportedUserByteCount: 6, savedVolume: true, settings: {}
                    },
                    observations: { userBytes: { available: true, value: [255,255,255,255,255,255] } },
                    settings: { bytes: [255,255,255,255,255,255] }
                })
            },
            {
                method: 'POST', match: '/api/v1/factory-reset', respond: ({ init }) => {
                    submitted = init;
                    return jsonResponse({
                        success: true, queued: true, operationId: 77,
                        state: 'pending_normal_boot', rebooting: true, target: 'normal'
                    }, 202);
                }
            }
        ]);
        const { unmount } = render(Page);
        const reset = await screen.findByRole('button', { name: /factory reset captured v1/i });
        expect(reset).toBeDisabled();
        await fireEvent.input(screen.getByLabelText(/type reset v1 to confirm/i), {
            target: { value: 'RESET V1' }
        });
        expect(reset).toBeEnabled();
        await fireEvent.click(reset);
        await screen.findByText(/queued as operation 77/i);
        expect(submitted.body.get('address')).toBe('AA:BB:CC:DD:EE:FF');
        expect(submitted.body.get('confirm')).toBe('RESET V1');
        unmount();
    });

    it('starts an offline draft from captured bytes without changing the detector', async () => {
        let savedPayload;
        installDefaultFetch([
            {
                method: 'POST', match: '/api/v1/profile', respond: ({ init }) => {
                    savedPayload = JSON.parse(init.body);
                    return jsonResponse({ success: true });
                }
            }
        ]);
        const { unmount } = render(Page);

        expect(await screen.findByText(/prefills the observed current numbers, but leaves volume unchanged/i))
            .toBeInTheDocument();
        await fireEvent.click(await screen.findByRole('button', { name: /start draft from captured settings/i }));
        await screen.findByText('Draft started from the last observed V1 user bytes. In-the-Box actions start off because the detector cannot report these app settings. No detector changes were made.');
        expect(screen.getByText('Creating new offline profile')).toBeInTheDocument();
        expect(screen.getByLabelText('X Band')).toBeChecked();
        expect(screen.getByLabelText('Detector volume')).toHaveValue('unchanged');

        await fireEvent.click(screen.getByLabelText('X Band'));
        await fireEvent.click(screen.getByRole('button', { name: /save as profile/i }));
        const modal = (await screen.findByText('Save Profile')).closest('.modal-box');
        await fireEvent.input(screen.getByLabelText('Profile Name'), {
            target: { value: 'Captured draft' }
        });
        await fireEvent.click(within(modal).getByRole('button', { name: /^save$/i }));
        await screen.findByText('Profile "Captured draft" saved');
        expect(savedPayload.settings.baseBytes).toEqual([255, 255, 255, 255, 255, 255]);
        expect(savedPayload.settings.xBand).toBe(false);
        unmount();
    });

    it('keeps partial capture fields explicitly unavailable', async () => {
        installDefaultFetch([{
            method: 'GET', match: '/api/v1/snapshot', respond: jsonResponse({
                available: true,
                address: 'AA:BB:CC:DD:EE:FF',
                firmware: { available: false, value: null },
                capabilities: { versionKnown: false },
                observations: {
                    userBytes: { available: false, value: null },
                    mode: { available: false, value: null },
                    displayOn: { available: false, value: null },
                    currentVolume: { available: false, main: null, muted: null },
                    savedVolume: { available: false, main: null, muted: null }
                },
                provenance: { captureTimedOut: true }
            })
        }]);
        const { unmount } = render(Page);

        await screen.findByText('The connection capture timed out. Available values are preserved; missing values remain unknown.');
        expect(screen.getByText('Firmware capabilities are unknown; the captured bytes are shown without feature claims.')).toBeInTheDocument();
        expect(screen.getByRole('button', { name: /start draft from captured settings/i })).toBeDisabled();
        unmount();
    });

    it('does not present future firmware as protocol-qualified', async () => {
        installDefaultFetch([{
            method: 'GET', match: '/api/v1/snapshot', respond: jsonResponse({
                available: true,
                address: 'AA:BB:CC:DD:EE:FF',
                firmware: { available: true, value: 50000 },
                capabilities: {
                    versionKnown: true,
                    gen2: false,
                    supportedUserByteCount: 0
                },
                observations: {
                    userBytes: { available: true, value: [255, 255, 255, 255, 255, 255] }
                },
                provenance: { captureTimedOut: false }
            })
        }]);
        const { unmount } = render(Page);

        await screen.findByText('This firmware version is outside the qualified Gen2 range; captured bytes are shown without feature claims.');
        expect(screen.queryByText(/Firmware-qualified:/)).toBeNull();
        unmount();
    });

    it('shows API error message when save profile fails', async () => {
        installDefaultFetch([
            { method: 'POST', match: '/api/v1/profile', respond: textResponse('bad save', 500) }
        ]);
        const { unmount } = render(Page);

        await screen.findByText('V1 Profiles');
        await fireEvent.click(screen.getByRole('button', { name: /new profile/i }));
        await fireEvent.click(screen.getByRole('button', { name: /save as profile/i }));
        const dialogTitle = await screen.findByText('Save Profile');
        const modal = dialogTitle.closest('.modal-box');
        await fireEvent.input(screen.getByLabelText('Profile Name'), {
            target: { value: 'Broken Profile' }
        });
        await fireEvent.click(within(modal).getByRole('button', { name: /^Save$/i }));

        await screen.findByText('Failed to save: bad save');
        unmount();
    });

    it.each([
        { entry: 'editor', error: '{"error":"Profile busy"}' },
        { entry: 'dialog', error: 'Profile busy' }
    ])('preserves the $entry save error body presentation', async ({ entry, error }) => {
        installDefaultFetch([
            { method: 'POST', match: '/api/v1/profile', respond: jsonResponse({ error: 'Profile busy' }, 409) },
            { method: 'GET', match: '/api/v1/profile?name=Daily%20Drive', respond: jsonResponse(savedProfileBody({
                name: 'Daily Drive', settings: { kBand: true }
            })) }
        ]);
        const { unmount } = render(Page);
        try {
            const row = (await screen.findByText('Daily Drive')).closest('.surface-panel');
            if (entry === 'editor') {
                await fireEvent.click(within(row).getByRole('button', { name: /^edit$/i }));
                await screen.findByText('Editing profile: Daily Drive');
                await fireEvent.click(screen.getByRole('button', { name: /^save profile$/i }));
            } else {
                await fireEvent.click(screen.getByRole('button', { name: /new profile/i }));
                await fireEvent.click(screen.getByRole('button', { name: /save as profile/i }));
                const modal = (await screen.findByText('Save Profile')).closest('.modal-box');
                await fireEvent.input(screen.getByLabelText('Profile Name'), {
                    target: { value: 'Another Profile' }
                });
                await fireEvent.click(within(modal).getByRole('button', { name: /^save$/i }));
            }
            await screen.findByText(`Failed to save: ${error}`);
        } finally {
            unmount();
        }
    });

    it('shows API error message when delete profile fails', async () => {
        installDefaultFetch([
            {
                method: 'POST',
                match: '/api/v1/profile/delete',
                respond: jsonResponse({ error: 'Profile not found' }, 404)
            }
        ]);
        const { unmount } = render(Page);

        const dailyDriveRow = (await screen.findByText('Daily Drive')).closest('.surface-panel');
        await fireEvent.click(within(dailyDriveRow).getByRole('button', { name: /^delete$/i }));

        await screen.findByText('Failed to delete: Profile not found');
        expect(screen.getByText('Daily Drive')).toBeInTheDocument();

        unmount();
    });
});
