import { savedProfileBody } from '../../test/fixtures/profile.js';
import { act, fireEvent, render, screen, waitFor, within } from '@testing-library/svelte';
import { afterEach, beforeEach, describe, expect, it, vi } from 'vitest';
import { installFixtureFetchMock, jsonResponse } from '../../test/fetch-mock.js';
import fixtures from '../../test/fixtures/wifi-api.json';
import Page from './+page.svelte';

function snapshot(xBand) {
    const result = structuredClone(fixtures.scenarios.v1_profile_routes['GET /api/v1/snapshot'][0].body);
    const bytes = [xBand ? 255 : 254, 255, 255, 255, 255, 255];
    result.settings.xBand = xBand;
    result.settings.bytes = bytes;
    result.observations.userBytes.value = bytes;
    return result;
}

function terminalStatus(kind = 'apply_profile', state = 'succeeded') {
    const empty = { requested: false, sent: false, verified: false, outcome: 'not_requested', reason: 'none' };
    const components = Object.fromEntries(
        ['userSettings', 'display', 'mode', 'volume', 'customFrequencies', 'factoryReset']
            .map((name) => [name, { ...empty }])
    );
    components.userSettings = { requested: true, sent: true, verified: true, outcome: 'verified', reason: 'none' };
    if (kind === 'factory_reset') {
        components.factoryReset = { requested: true, sent: true, verified: false, outcome: 'sent', reason: 'factory_default_unverified' };
    }
    return {
        operationId: 42, kind, source: 'maintenance_ui', profileName: 'No X',
        targetAddress: 'AA:BB:CC:DD:EE:FF', returnToMaintenance: true,
        state, result: state, terminal: true, components,
        reason: state === 'succeeded' ? 'none' : kind === 'factory_reset'
            ? 'factory_reset_scope_unverified' : 'recapture_timed_out'
    };
}

function deferredResponse() {
    let resolve;
    const promise = new Promise((finish) => { resolve = finish; });
    return { promise, async finish(response) {
        await act(async () => { resolve(response); await promise; });
        await act();
    } };
}

function installProfiles(overrides) {
    return installFixtureFetchMock(['frontend_core_routes', 'v1_profile_routes'], [
        ...overrides,
        { method: 'GET', match: '/api/v1/profiles', respond: jsonResponse({
            schemaVersion: 4, profiles: [{ name: 'No X', description: '' }]
        }) },
        { method: 'GET', match: '/api/v1/profile?name=No%20X', respond: jsonResponse(savedProfileBody({
            schemaVersion: 4, name: 'No X', settings: { xBand: false }
        })) }
    ]);
}

beforeEach(() => {
    const values = new Map();
    Object.defineProperty(window, 'localStorage', { configurable: true, value: {
        getItem: (key) => values.get(key) ?? null,
        setItem: (key, value) => values.set(key, String(value)),
        removeItem: (key) => values.delete(key)
    } });
});
afterEach(() => vi.restoreAllMocks());

function requestedSnapshot(xBand, extra = {}) {
    const fresh = snapshot(xBand);
    return {
        ...fresh, ...extra, available: true, source: 'requested-readback', operationId: 42,
        capabilities: {
            ...fresh.capabilities, versionKnown: true, gen2: true, modeObservation: true,
            displayActive: true, allVolume: true, savedVolume: true, customSweeps: true
        },
        firmware: { value: 41039 }
    };
}

function captureStatus(state, reason = state === 'succeeded' ? 'none' : 'recapture_timed_out') {
    const status = terminalStatus('capture_profile', state);
    status.components.userSettings = { requested: false, sent: false, verified: false,
        outcome: 'not_requested', reason: 'none' };
    return { ...status, reason, profileName: '' };
}

function captureRoutes(status, result) {
    return [
        { method: 'GET', match: '/api/v1/snapshot', respond: jsonResponse(snapshot(true)) },
        { method: 'POST', match: '/api/v1/capture', respond: ({ init }) => {
            expect(init.body.get('address')).toBe('AA:BB:CC:DD:EE:FF');
            return jsonResponse({ success: true, queued: true, operationId: 42,
                state: 'pending_normal_boot', rebooting: true, target: 'normal' }, 202);
        } },
        { method: 'GET', match: '/api/autopush/status?operationId=42', respond: jsonResponse(status) },
        { method: 'GET', match: '/api/v1/capture?operationId=42', respond: jsonResponse(result) }
    ];
}

async function requestCapture() {
    await fireEvent.click(await screen.findByRole('button', { name: 'Read fresh from V1' }));
}

async function nameAndSubmit(name) {
    await fireEvent.click(screen.getByRole('button', { name: 'Name and Save…' }));
    const dialog = screen.getByText('Save Profile').closest('.modal-box');
    await fireEvent.input(within(dialog).getByLabelText('Profile Name'), { target: { value: name } });
    await fireEvent.click(within(dialog).getByRole('button', { name: /^Save$/ }));
}

describe('deliberate detector capture and save', () => {
    it('reviews fresh X off with missing volume and verifies fresh bytes after a busy reopen', async () => {
        const name = 'Fresh capture';
        const observed = requestedSnapshot(false);
        observed.observations.savedVolume = { available: false, main: null, muted: null };
        observed.observations.currentVolume = { available: false, main: null, muted: null };
        let saved;
        let readbacks = 0;
        installProfiles([
            ...captureRoutes(captureStatus('partial'), observed),
            { method: 'POST', match: '/api/v1/profile', respond: ({ init }) => {
                expect(saved).toBeUndefined();
                saved = JSON.parse(init.body);
                return jsonResponse({ success: true, editRevision: '0000000000000001' });
            } },
            { method: 'GET', match: '/api/v1/profile?name=Fresh%20capture', respond: () => {
                readbacks += 1;
                if (readbacks === 1) return jsonResponse({ error: 'Profile storage busy; retry' }, 409);
                return jsonResponse({ ...saved, editRevision: '0000000000000001',
                    settings: { ...observed.settings, bytes: saved.settings.bytes } });
            } }
        ]);
        const { unmount } = render(Page);
        try {
            await screen.findByText('FF FF FF FF FF FF'); // Same-address cache has X on.
            await requestCapture();
            const review = await screen.findByRole('region', { name: 'Review fresh detector capture' });
            expect(within(review).getByText('X Band').nextElementSibling).toHaveTextContent('Off');
            expect(within(review).getByText('Saved volume').nextElementSibling).toHaveTextContent('Missing from readback');
            expect(within(review).getByText(/Partial read/)).toBeVisible();
            expect(saved).toBeUndefined();

            await fireEvent.click(within(review).getByRole('button', { name: 'Name and Save…' }));
            await fireEvent.click(within(screen.getByText('Save Profile').closest('.modal-box'))
                .getByRole('button', { name: 'Cancel' }));
            expect(saved).toBeUndefined();

            await nameAndSubmit(name);
            await screen.findByText('Profile "Fresh capture" saved and verified');
            expect(saved).toMatchObject({ name, createOnly: true, settings: { bytes: [254, 255, 255, 255, 255, 255] },
                detector: { volume: { policy: 'unchanged' } } });
            expect(readbacks).toBe(2);
            expect(screen.queryByRole('region', { name: 'Review fresh detector capture' })).not.toBeInTheDocument();
        } finally { unmount(); }
    });

    it.each([
        ['preserves the empty sweep slot on save and reopen', false],
        ['warns when readback shifts Ka into the empty sweep slot', true]
    ])('%s', async (_description, shiftReadback) => {
        const observed = requestedSnapshot(false);
        const slots = [
            { index: 0, lowerMHz: 23910, upperMHz: 24250 },
            { index: 1, lowerMHz: 0, upperMHz: 0 },
            { index: 2, lowerMHz: 33800, upperMHz: 33900 }
        ];
        observed.observations.customFrequencies = {
            definitionsAvailable: true, sectionsAvailable: true, maxIndexAvailable: true,
            maxIndex: 2, effectiveDefinitions: slots,
            sections: [
                { index: 0, lowerMHz: 23908, upperMHz: 24252 },
                { index: 1, lowerMHz: 33398, upperMHz: 36002 }
            ]
        };
        let posted;
        let reopened;
        installProfiles([
            ...captureRoutes(captureStatus('succeeded'), observed),
            { method: 'POST', match: '/api/v1/profile', respond: ({ init }) => {
                posted = JSON.parse(init.body);
                return jsonResponse({ success: true, editRevision: '0000000000000001' });
            } },
            { method: 'GET', match: '/api/v1/profile?name=Sweeps', respond: () => {
                reopened = structuredClone(posted);
                if (shiftReadback) {
                    reopened.detector.customFrequencies.definitions = [
                        slots[0], { ...slots[2], index: 1 }, { ...slots[1], index: 2 }
                    ];
                }
                return jsonResponse({ ...reopened, editRevision: '0000000000000001',
                    settings: { ...observed.settings, bytes: reopened.settings.bytes } });
            } }
        ]);
        const { unmount } = render(Page);
        try {
            await requestCapture();
            await screen.findByRole('region', { name: 'Review fresh detector capture' });
            await nameAndSubmit('Sweeps');
            const message = await screen.findByText(/^Profile "Sweeps" (was saved|saved and verified)/);
            if (shiftReadback) {
                expect(message).toHaveTextContent('Its values could not be confirmed on reopening');
                expect(screen.queryByText(/saved and verified/)).not.toBeInTheDocument();
            } else {
                expect(posted.detector.customFrequencies.definitions).toEqual(slots);
                expect(reopened.detector.customFrequencies.definitions).toEqual(slots);
                expect(message).toHaveTextContent('saved and verified');
            }
        } finally { unmount(); }
    });

    it.each([
        ['companion_owns_detector', /still controlled the detector/],
        ['wrong_detector', /did not match the captured detector/],
        ['interrupted', /interrupted before it finished/]
    ])('reports %s and offers no save result', async (reason, message) => {
        installProfiles(captureRoutes(captureStatus('failed', reason), requestedSnapshot(false)));
        const { unmount } = render(Page);
        try {
            await requestCapture();
            await screen.findByText(message);
            expect(screen.queryByRole('button', { name: 'Name and Save…' })).not.toBeInTheDocument();
            expect(fetch.mock.calls.some(([path]) => path === '/api/v1/capture?operationId=42')).toBe(false);
        } finally { unmount(); }
    });

    it.each([
        { source: 'normal-runtime-connect' },
        { address: 'AA:BB:CC:DD:EE:01' },
        { operationId: 41 }
    ])('rejects mismatched capture payload %j', async (override) => {
        installProfiles(captureRoutes(captureStatus('succeeded'), { ...requestedSnapshot(false), ...override }));
        const { unmount } = render(Page);
        try {
            await requestCapture();
            await screen.findByText(/could not load the result for this read/);
            expect(screen.queryByRole('button', { name: 'Name and Save…' })).not.toBeInTheDocument();
        } finally { unmount(); }
    });

    it('keeps a storage collision in the naming dialog and never retries as an overwrite', async () => {
        const writes = [];
        installProfiles([
            ...captureRoutes(captureStatus('succeeded'), requestedSnapshot(false)),
            { method: 'POST', match: '/api/v1/profile', respond: ({ init }) => {
                writes.push(JSON.parse(init.body));
                return jsonResponse({ error: 'Profile already exists' }, 409);
            } }
        ]);
        const { unmount } = render(Page);
        try {
            await requestCapture();
            await screen.findByRole('region', { name: 'Review fresh detector capture' });
            await nameAndSubmit('Disposable collision');
            await screen.findByText('Failed to save: Profile already exists');
            expect(writes).toHaveLength(1);
            expect(writes[0]).toMatchObject({ createOnly: true, name: 'Disposable collision' });
            expect(writes[0]).not.toHaveProperty('editRevision');
            expect(screen.getByLabelText('Profile Name')).toHaveValue('Disposable collision');
        } finally { unmount(); }
    });
});

describe('captured settings after detector operations', () => {
    it('refreshes verified settings before a new captured draft without overwriting an open editor', async () => {
        const refresh = deferredResponse();
        let snapshotReads = 0;
        let savedPayload;
        installProfiles([
            { method: 'GET', match: '/api/v1/snapshot', respond: () =>
                ++snapshotReads === 1 ? jsonResponse(snapshot(true)) : refresh.promise },
            { method: 'POST', match: '/api/v1/apply', respond: jsonResponse({
                success: true, queued: true, operationId: 42, state: 'pending_normal_boot',
                rebooting: true, target: 'normal'
            }, 202) },
            { method: 'GET', match: '/api/autopush/status?operationId=42', respond: jsonResponse(terminalStatus()) },
            { method: 'POST', match: '/api/v1/profile', respond: ({ init }) => {
                savedPayload = JSON.parse(init.body);
                return jsonResponse({ success: true });
            } }
        ]);
        const { unmount } = render(Page);
        try {
            await screen.findByText('FF FF FF FF FF FF');
            const row = (await screen.findByText('No X')).closest('.surface-panel');
            await fireEvent.click(within(row).getByRole('button', { name: /^edit$/i }));
            await screen.findByText('Editing profile: No X');
            await fireEvent.click(screen.getByLabelText('X Band'));
            expect(screen.getByLabelText('X Band')).toBeChecked();
            await fireEvent.click(screen.getByRole('button', { name: /apply saved profile to v1/i }));
            await screen.findByText(/Captured settings will refresh when/);
            expect(screen.queryByRole('button', { name: /start draft from captured settings/i })).not.toBeInTheDocument();
            await screen.findByText('Applied and verified', {}, { timeout: 3000 });
            expect(snapshotReads).toBe(2);
            expect(screen.queryByRole('button', { name: /start draft from captured settings/i })).not.toBeInTheDocument();
            await refresh.finish(jsonResponse(snapshot(false)));
            await screen.findByText('FE FF FF FF FF FF');
            // A refresh updates the source, not the user's independent edits.
            expect(screen.getByLabelText('X Band')).toBeChecked();
            await fireEvent.click(screen.getByRole('button', { name: /start draft from captured settings/i }));
            expect(screen.getByLabelText('X Band')).not.toBeChecked();
            await fireEvent.click(screen.getByRole('button', { name: /save as profile/i }));
            await fireEvent.input(screen.getByLabelText('Profile Name'), { target: { value: 'Captured after apply' } });
            const dialog = screen.getByText('Save Profile').closest('.modal-box');
            await fireEvent.click(within(dialog).getByRole('button', { name: /^save$/i }));
            await screen.findByText('Profile "Captured after apply" saved');
            expect(savedPayload.settings.xBand).toBe(false);
            expect(savedPayload.settings.baseBytes).toEqual([254, 255, 255, 255, 255, 255]);
        } finally { unmount(); }
    });

    it.each([
        ['apply_profile', 'succeeded'], ['apply_profile', 'failed'], ['factory_reset', 'partial']
    ])('refreshes a resumed %s operation ending as %s and rejects a late initial snapshot', async (kind, state) => {
        window.localStorage.setItem('v1simple.detectorSettingsOperationId', '42');
        const initial = deferredResponse();
        let snapshotReads = 0;
        installProfiles([
            { method: 'GET', match: '/api/v1/snapshot', respond: () =>
                ++snapshotReads === 1 ? initial.promise : jsonResponse(snapshot(false)) },
            { method: 'GET', match: '/api/autopush/status?operationId=42', respond: jsonResponse(terminalStatus(kind, state)) }
        ]);
        const { unmount } = render(Page);
        try {
            await screen.findByText('FE FF FF FF FF FF');
            expect(snapshotReads).toBe(2);
            await initial.finish(jsonResponse(snapshot(true)));
            expect(screen.queryByText('FF FF FF FF FF FF')).not.toBeInTheDocument();
            await fireEvent.click(screen.getByRole('button', { name: /start draft from captured settings/i }));
            expect(screen.getByLabelText('X Band')).not.toBeChecked();
        } finally { unmount(); }
    });

    it('keeps captured actions unavailable when the terminal refresh fails', async () => {
        window.localStorage.setItem('v1simple.detectorSettingsOperationId', '42');
        const terminal = deferredResponse();
        let snapshotReads = 0;
        installProfiles([
            { method: 'GET', match: '/api/v1/snapshot', respond: () =>
                ++snapshotReads === 1 ? jsonResponse(snapshot(true)) : jsonResponse({}, 503) },
            { method: 'GET', match: '/api/autopush/status?operationId=42', respond: () => terminal.promise }
        ]);
        const { unmount } = render(Page);
        try {
            await screen.findByText('FF FF FF FF FF FF');
            await terminal.finish(jsonResponse(terminalStatus()));
            await waitFor(() => expect(snapshotReads).toBe(2));
            await screen.findByText(/No detector settings have been captured yet/);
            expect(screen.queryByText('FF FF FF FF FF FF')).not.toBeInTheDocument();
            expect(screen.queryByRole('button', { name: /start draft from captured settings/i })).not.toBeInTheDocument();
        } finally { unmount(); }
    });
});
