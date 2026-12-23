import { fireEvent, render, screen, waitFor } from '@testing-library/svelte';
import { afterEach, describe, expect, it, vi } from 'vitest';

import { installFetchMock, installFixtureFetchMock, jsonResponse } from '../../test/fetch-mock.js';
import fixtures from '../../test/fixtures/wifi-api.json';
import Page from './+page.svelte';

const audio = fixtures.scenarios.audio_settings_success['GET /api/audio/settings'][0].body;
const detector = fixtures.scenarios.v1_profile_routes['GET /api/v1/snapshot'][0].body;

function installDefaultFetch(overrides = []) {
    return installFixtureFetchMock('audio_settings_success', [
        ...overrides,
        { method: 'GET', match: '/api/v1/snapshot', respond: jsonResponse(detector) }
    ]);
}

describe('audio route page', () => {
    afterEach(() => {
        vi.restoreAllMocks();
    });

    it('loads audio settings from the dedicated audio API', async () => {
        const fetchMock = installDefaultFetch();
        const { unmount } = render(Page);

        await screen.findByRole('button', { name: /save audio settings/i });
        await waitFor(() => {
            expect(fetchMock.mock.calls.some(([url]) => url === '/api/audio/settings')).toBe(true);
        });
        expect(screen.getByText(/Ka 34\.712 ahead 2 bogeys/)).toBeInTheDocument();
        expect(screen.getByText('72%')).toBeInTheDocument();
        expect(
            screen.getByText(
                'Save your changes to use them during normal drive mode.'
            )
        ).toBeInTheDocument();

        unmount();
    });

    it('reads the committed volume when the page reopens during a save', async () => {
        const gate = Promise.withResolvers();
        let voiceVolume = audio.voiceVolume;
        installDefaultFetch([
            { method: 'GET', match: '/api/audio/settings', respond: () => jsonResponse({ ...audio, voiceVolume }) },
            { method: 'POST', match: '/api/audio/settings', respond: async ({ init }) => {
                await gate.promise;
                voiceVolume = Number(init.body.get('voiceVolume'));
                return jsonResponse({ success: true });
            } }
        ]);
        const first = render(Page);
        const slider = await screen.findByRole('slider', { name: /^volume level/i });
        await fireEvent.input(slider, { target: { value: '0' } });
        await fireEvent.click(screen.getByRole('button', { name: 'Save Audio Settings' }));
        first.unmount();
        render(Page);
        gate.resolve();
        expect(await screen.findByRole('slider', { name: /^volume level/i })).toHaveValue('0');
        expect(voiceVolume).toBe(0);
    });

    it('shows load error when the settings request fails', async () => {
        installFetchMock(
            [
                {
                    method: 'GET',
                    match: '/api/audio/settings',
                    respond: () => Promise.reject(new Error('offline'))
                }
            ],
            jsonResponse({})
        );
        const { unmount } = render(Page);

        await screen.findByText('Failed to load settings');
        unmount();
    });

    it('shows load error and disables saving when the settings request returns an HTTP error', async () => {
        const fetchMock = installFetchMock(
            [
                {
                    method: 'GET',
                    match: '/api/audio/settings',
                    respond: jsonResponse({ error: 'boom' }, 500)
                }
            ],
            jsonResponse({})
        );
        const { unmount } = render(Page);

        await screen.findByText('Failed to load settings');
        expect(screen.queryByRole('button', { name: /save audio settings/i })).not.toBeInTheDocument();
        expect(
            fetchMock.mock.calls.some(
                ([url, init]) => url === '/api/audio/settings' && init?.method === 'POST'
            )
        ).toBe(false);
        unmount();
    });

    it.each([{ voiceVolume: 72 }, { ...audio, stealthEnabled: 0 }])(
        'offers retry without showing invented values after an incomplete or invalid initial read', async (invalid) => {
            let reads = 0;
            installDefaultFetch([{ method: 'GET', match: '/api/audio/settings',
                respond: () => jsonResponse(++reads === 1 ? invalid : audio) }]);
            render(Page);
            await screen.findByText('Failed to load settings');
            expect(screen.queryByRole('checkbox', { name: /enable stealth mode/i })).not.toBeInTheDocument();
            await fireEvent.click(screen.getByRole('button', { name: /retry audio settings/i }));
            expect(await screen.findByRole('checkbox', { name: /enable stealth mode/i })).toBeChecked();
        }
    );

    it('requires all audio settings before confirming a saved volume', async () => {
        let reads = 0;
        installDefaultFetch([{ method: 'GET', match: '/api/audio/settings',
            respond: () => jsonResponse(++reads === 2 ? { voiceVolume: 80 } : { ...audio, voiceVolume: reads === 1 ? 72 : 80 }) }]);
        render(Page);
        await fireEvent.input(await screen.findByRole('slider', { name: /^volume level/i }), { target: { value: '80' } });
        await fireEvent.click(screen.getByRole('button', { name: /save audio settings/i }));
        await screen.findByText(/could not confirm the saved audio settings/i);
        expect(screen.getByRole('button', { name: /save audio settings/i })).toBeDisabled();
        expect(screen.getByRole('checkbox', { name: /enable stealth mode/i })).toBeChecked();
        await fireEvent.click(screen.getByRole('button', { name: /retry audio settings/i }));
        await screen.findByText('Audio settings saved!');
        expect(screen.getByRole('slider', { name: /^volume level/i })).toHaveValue('80');
    });

    it('shows both reductions as off on 4.1036 without changing stored preferences', async () => {
        const stored = { ...audio };
        let submitted;
        installDefaultFetch([
            { method: 'GET', match: '/api/v1/snapshot', respond: jsonResponse({
                ...detector, firmware: { available: true, value: 41036 },
                capabilities: { ...detector.capabilities, savedVolume: false }
            }) },
            { method: 'GET', match: '/api/audio/settings', respond: () => jsonResponse(stored) },
            { method: 'POST', match: '/api/audio/settings', respond: ({ init }) => {
                submitted = [...init.body];
                stored.voiceVolume = Number(init.body.get('voiceVolume'));
                return jsonResponse({ success: true });
            } }
        ]);
        render(Page);
        expect(await screen.findAllByText(/last connected V1.*saved volume requires V1 firmware 4\.1037/)).toHaveLength(2);
        for (const name of [/^Enable Volume Fade/, /^Enable Speed Mute/]) {
            const toggle = screen.getByRole('checkbox', { name });
            expect(toggle).toBeDisabled();
            expect(toggle).not.toBeChecked();
        }
        expect(screen.queryByRole('slider', { name: /^Reduced Volume/ })).not.toBeInTheDocument();
        expect(screen.queryByRole('slider', { name: /^V1 Alert Volume/ })).not.toBeInTheDocument();
        await fireEvent.input(screen.getByRole('slider', { name: /^Volume Level/ }), { target: { value: '80' } });
        await fireEvent.click(screen.getByRole('button', { name: 'Save Audio Settings' }));
        await screen.findByText('Audio settings saved!');
        expect(submitted).toEqual([['voiceVolume', '80']]);
    });

    it.each([
        ['4.1037', { ...detector, firmware: { available: true, value: 41037 } }],
        ['an unknown version', { ...detector, firmware: { available: false },
            capabilities: { versionKnown: false, savedVolume: false } }],
        ['no detector snapshot', { available: false }]
    ])('keeps volume settings editable with %s', async (_, snapshot) => {
        installDefaultFetch([{ method: 'GET', match: '/api/v1/snapshot', respond: jsonResponse(snapshot) }]);
        render(Page);
        for (const name of [/^Enable Volume Fade/, /^Enable Speed Mute/]) {
            const toggle = await screen.findByRole('checkbox', { name });
            expect(toggle).toBeEnabled();
            expect(toggle).toBeChecked();
        }
    });

    it('disables dependent toggles when voice alerts are disabled', async () => {
        installDefaultFetch([
            {
                method: 'GET',
                match: '/api/audio/settings',
                respond: jsonResponse({
                    ...audio,
                    voiceAlertMode: 0,
                    voiceDirectionEnabled: true,
                    announceBogeyCount: true,
                    muteVoiceIfVolZero: true,
                    announceSecondaryAlerts: true
                })
            }
        ]);
        const { unmount } = render(Page);

        await screen.findByRole('button', { name: /save audio settings/i });
        expect(screen.getByText(/\(silent\)/i)).toBeInTheDocument();
        expect(screen.getByRole('checkbox', { name: /include direction/i })).toBeDisabled();
        expect(screen.getByRole('checkbox', { name: /announce bogey count/i })).toBeDisabled();
        expect(screen.getByRole('checkbox', { name: /mute voice at volume 0/i })).toBeDisabled();
        expect(screen.getByRole('checkbox', { name: /announce secondary alerts/i })).toBeDisabled();
        expect(screen.queryByRole('checkbox', { name: 'Laser' })).not.toBeInTheDocument();

        await fireEvent.change(screen.getByRole('combobox', { name: 'Voice Content' }), { target: { value: '3' } });
        expect(screen.getByRole('checkbox', { name: /announce secondary alerts/i })).toBeEnabled();
        expect(screen.getByRole('checkbox', { name: 'Laser' })).toBeChecked();

        unmount();
    });

    it.each([
        [/^Include Direction/, 'voiceDirectionEnabled'],
        [/^Announce Bogey Count/, 'announceBogeyCount'],
        [/^Mute Voice at Volume 0/, 'muteVoiceIfVolZero'],
        [/^Announce Secondary Alerts/, 'announceSecondaryAlerts'],
        ['Laser', 'secondaryLaser'],
        ['Ka Band', 'secondaryKa'],
        ['K Band', 'secondaryK'],
        ['X Band', 'secondaryX'],
        [/^Enable Volume Fade/, 'alertVolumeFadeEnabled'],
        [/^Enable Speed Mute/, 'speedMuteEnabled'],
        [/^Mute Voice Alerts/, 'speedMuteVoice'],
        [/^Enable Stealth Mode/, 'stealthEnabled']
    ])('saves only the field controlled by %s', async (name, key) => {
        const stored = { ...audio };
        let submitted;
        installDefaultFetch([
            { method: 'GET', match: '/api/audio/settings', respond: () => jsonResponse(stored) },
            { method: 'POST', match: '/api/audio/settings', respond: ({ init }) => {
                submitted = [...init.body];
                stored[key] = init.body.get(key) === 'true';
                return jsonResponse({ success: true });
            } }
        ]);
        const { unmount } = render(Page);
        try {
            await fireEvent.click(await screen.findByRole('checkbox', { name }));
            await fireEvent.click(screen.getByRole('button', { name: 'Save Audio Settings' }));
            await screen.findByText('Audio settings saved!');
            expect(submitted).toEqual([[key, String(!audio[key])]]);
            expect(screen.getByRole('checkbox', { name }).checked).toBe(!audio[key]);
        } finally { unmount(); }
    });

    it('saves the five fade and speed sliders together and shows the device readback', async () => {
        const fields = [
            ['fade-delay', 'Delay (seconds)', 1, 10, 8, '8s'],
            ['fade-volume', 'Reduced Volume', 1, 9, 4, 'Level 4'],
            ['speed-mute-threshold', 'Mute Below (mph)', 5, 60, 28, '28 mph'],
            ['speed-mute-hysteresis', 'Hysteresis (mph)', 1, 10, 2, '2 mph'],
            ['speed-mute-volume', 'V1 Alert Volume', 0, 9, 0, '0 (silent)']
        ];
        const saved = { ...audio };
        let submitted;
        installDefaultFetch([
            { method: 'GET', match: '/api/audio/settings', respond: () => jsonResponse(saved) },
            { method: 'POST', match: '/api/audio/settings', respond: ({ init }) => {
                submitted = Object.fromEntries(init.body);
                for (const [key, value] of init.body) saved[key] = Number(value);
                saved.speedMuteVolume = 1;
                return jsonResponse({ success: true });
            } }
        ]);
        const { unmount } = render(Page);
        try {
            for (const [id, label, min, max, value, readout] of fields) {
                const slider = await screen.findByRole('slider', { name: (name) => name.startsWith(label) });
                expect(slider).toHaveAttribute('id', id);
                expect(slider).toHaveAttribute('min', String(min));
                expect(slider).toHaveAttribute('max', String(max));
                await fireEvent.input(slider, { target: { value: String(value) } });
                expect(slider).toHaveAccessibleName(`${label} ${readout}`);
            }
            await fireEvent.click(screen.getByRole('button', { name: 'Save Audio Settings' }));
            await screen.findByText(/device reports different audio settings/);
            expect(submitted).toEqual({
                alertVolumeFadeDelaySec: '8', alertVolumeFadeVolume: '4',
                speedMuteThresholdMph: '28', speedMuteHysteresisMph: '2', speedMuteVolume: '0'
            });
            expect(screen.getByRole('slider', { name: 'V1 Alert Volume 1' })).toHaveValue('1');
        } finally { unmount(); }
    });

    it('keeps a Quiet Screen change from another editor when saving speaker volume', async () => {
        let stealthEnabled = false;
        let voiceVolume = 72;
        let submitted;
        installDefaultFetch([
            { method: 'GET', match: '/api/audio/settings', respond: () => jsonResponse({ ...audio, stealthEnabled, voiceVolume }) },
            { method: 'POST', match: '/api/audio/settings', respond: ({ init }) => {
                submitted = init.body;
                if (submitted.has('stealthEnabled')) stealthEnabled = submitted.get('stealthEnabled') === 'true';
                if (submitted.has('voiceVolume')) voiceVolume = Number(submitted.get('voiceVolume'));
                return jsonResponse({ success: true });
            } }
        ]);
        render(Page);
        const volume = await screen.findByRole('slider', { name: /^volume level/i });
        expect(screen.getByRole('checkbox', { name: /enable stealth mode/i })).not.toBeChecked();
        stealthEnabled = true;
        await fireEvent.input(volume, { target: { value: '80' } });
        await fireEvent.click(screen.getByRole('button', { name: /save audio settings/i }));
        await screen.findByText('Audio settings saved!');
        expect(stealthEnabled).toBe(true);
        expect(voiceVolume).toBe(80);
        expect([...submitted.entries()]).toEqual([['voiceVolume', '80']]);
        expect(await screen.findByRole('checkbox', { name: /enable stealth mode/i })).toBeChecked();
    });

    it('requires a fresh read after a lost save reply and keeps later edits on retry', async () => {
        let reads = 0;
        const writes = [];
        let voiceVolume = 72;
        installDefaultFetch([
            { method: 'GET', match: '/api/audio/settings', respond: () => ++reads === 2
                ? jsonResponse({ error: 'unavailable' }, 503) : jsonResponse({ ...audio, voiceVolume }) },
            { method: 'POST', match: '/api/audio/settings', respond: ({ init }) => {
                writes.push([...init.body.entries()]);
                voiceVolume = Number(init.body.get('voiceVolume'));
                if (writes.length === 1) throw new Error('lost response');
                return jsonResponse({ success: true });
            } }
        ]);
        render(Page);
        await fireEvent.input(await screen.findByRole('slider', { name: /^volume level/i }), { target: { value: '80' } });
        await fireEvent.click(screen.getByRole('button', { name: /save audio settings/i }));
        await screen.findByText(/could not confirm the saved audio settings/i);
        expect(screen.getByRole('button', { name: /save audio settings/i })).toBeDisabled();
        await fireEvent.input(screen.getByRole('slider', { name: /^volume level/i }), { target: { value: '72' } });
        await fireEvent.click(screen.getByRole('button', { name: /retry audio settings/i }));
        await screen.findByText(/save reply was lost or unreadable/i);
        expect(screen.getByRole('slider', { name: /^volume level/i })).toHaveValue('72');
        await fireEvent.click(screen.getByRole('button', { name: /save audio settings/i }));
        await screen.findByText('Audio settings saved!');
        expect(writes).toEqual([[['voiceVolume', '80']], [['voiceVolume', '72']]]);
        expect(screen.getByRole('button', { name: /save audio settings/i })).toBeDisabled();
    });

    it('shows the reported value when an acknowledged write disagrees with readback', async () => {
        installDefaultFetch();
        render(Page);
        await fireEvent.input(await screen.findByRole('slider', { name: /^volume level/i }), { target: { value: '80' } });
        await fireEvent.click(screen.getByRole('button', { name: /save audio settings/i }));
        await screen.findByText(/device reports different audio settings/i);
        expect(screen.getByRole('slider', { name: /^volume level/i })).toHaveValue('72');
    });

    it('shows an error message when save fails', async () => {
        installDefaultFetch([
            {
                method: 'POST',
                match: '/api/audio/settings',
                respond: jsonResponse({ success: false }, 500)
            }
        ]);
        const { unmount } = render(Page);

        const saveButton = await screen.findByRole('button', { name: /save audio settings/i });
        await fireEvent.input(screen.getByRole('slider', { name: /^volume level/i }), { target: { value: '80' } });
        await fireEvent.click(saveButton);

        await screen.findByText('Failed to save settings');
        unmount();
    });
});
