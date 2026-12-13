import { baseline as slotCatalog } from './autopush/slotTestDevice.js';
import { createRawSnippet, flushSync, tick } from 'svelte';
import { fireEvent, render, screen, waitFor } from '@testing-library/svelte';
import { afterEach, beforeEach, describe, expect, it, vi } from 'vitest';

import { installFetchMock, installFixtureFetchMock, jsonResponse } from '../test/fetch-mock.js';

vi.mock('$app/state', async () => {
    const { SvelteURL } = await import('svelte/reactivity');
    return {
        page: {
            url: new SvelteURL('http://localhost/')
        }
    };
});

import { page } from '$app/state';
import Layout from './+layout.svelte';
import Dashboard from './+page.svelte';
import AudioPage from './audio/+page.svelte';
import DisplayPage from './colors/+page.svelte';
import ObdPage from './obd/+page.svelte';
import SettingsPage from './settings/+page.svelte';
import AutoPush from './autopush/+page.svelte';
import fixtures from '../test/fixtures/wifi-api.json';

function setPath(path) {
    page.url.href = new URL(path, 'http://localhost').href;
}

function createMemoryStorage() {
    const values = new Map();
    return {
        getItem: vi.fn((key) => (values.has(key) ? values.get(key) : null)),
        setItem: vi.fn((key, value) => values.set(String(key), String(value))),
        removeItem: vi.fn((key) => values.delete(key)),
        clear: vi.fn(() => values.clear())
    };
}

function installStorage(name) {
    const storage = createMemoryStorage();
    Object.defineProperty(window, name, { value: storage, configurable: true });
    vi.stubGlobal(name, storage);
    return storage;
}

function childSnippet(text = 'Route content') {
    return createRawSnippet(() => ({
        render: () => `<section aria-label="test child">${text}</section>`
    }));
}

function renderLayout(props = {}) {
    return render(Layout, { children: childSnippet(), ...props });
}

function installLayoutFetch() {
    installFetchMock(
        [{ method: 'GET', match: '/api/device/settings', respond: jsonResponse({}) }],
        jsonResponse({})
    );
}

function installDesktopMedia(matches = false) {
    const listeners = new Set();
    const media = {
        matches,
        media: '(min-width: 48rem)',
        addEventListener: vi.fn((type, listener) => {
            if (type === 'change') listeners.add(listener);
        }),
        removeEventListener: vi.fn((type, listener) => {
            if (type === 'change') listeners.delete(listener);
        }),
        change(next) {
            media.matches = next;
            for (const listener of listeners) listener(media);
        }
    };
    vi.stubGlobal('matchMedia', vi.fn(() => media));
    return media;
}

describe('root layout', () => {
    let desktopMedia;

    beforeEach(() => {
        desktopMedia = installDesktopMedia();
        installStorage('sessionStorage');
        installStorage('localStorage');
        document.documentElement.dataset.theme = 'amethyst';
        document.documentElement.classList.remove('light');
        document.documentElement.classList.add('dark');
        document.documentElement.style.colorScheme = 'dark';
        setPath('/');
    });

    afterEach(() => {
        vi.useRealTimers();
        vi.restoreAllMocks();
        vi.unstubAllGlobals();
    });

    it('renders grouped navigation and marks the active route with aria-current', () => {
        installFetchMock(
            [{ method: 'GET', match: '/api/device/settings', respond: jsonResponse({}) }],
            jsonResponse({})
        );
        setPath('/colors');

        const { unmount } = renderLayout();

        expect(screen.getByRole('region', { name: /test child/i })).toHaveTextContent(
            'Route content'
        );
        expect(screen.getAllByText('Valentine One').length).toBeGreaterThan(0);
        expect(screen.getAllByText('Connections').length).toBeGreaterThan(0);
        expect(screen.getAllByText('System').length).toBeGreaterThan(0);
        const displayLinks = screen.getAllByRole('link', { name: 'Display' });
        expect(displayLinks.every((link) => link.getAttribute('aria-current') === 'page')).toBe(true);
        expect(screen.getAllByRole('link', { name: 'Profiles' }).every((link) => !link.hasAttribute('aria-current'))).toBe(true);
        expect(screen.queryByRole('link', { name: 'Logs' })).not.toBeInTheDocument();
        for (const link of screen.getAllByRole('link', { name: 'First use' })) {
            expect(link).toHaveAttribute('href', '/first-use.html');
            expect(link).toHaveAttribute('data-sveltekit-reload');
        }

        unmount();
    });

    it('updates the route header and active navigation after the mounted page changes', async () => {
        installLayoutFetch();
        const { unmount } = renderLayout();
        expect(screen.getByRole('heading', { level: 1 })).toHaveTextContent('Dashboard');

        setPath('/profiles');

        await waitFor(() => {
            expect(screen.getByRole('heading', { level: 1 })).toHaveTextContent('Profiles');
            expect(screen.getAllByRole('link', { name: 'Profiles' }).every((link) => link.getAttribute('aria-current') === 'page')).toBe(true);
            expect(screen.getAllByRole('link', { name: 'Dashboard' }).every((link) => !link.hasAttribute('aria-current'))).toBe(true);
        });
        unmount();
    });

    it('defaults to the amethyst theme in dark mode', async () => {
        installLayoutFetch();
        const { unmount } = renderLayout();

        await waitFor(() => {
            expect(document.documentElement).toHaveAttribute('data-theme', 'amethyst');
            expect(document.documentElement).toHaveClass('dark');
        });
        expect(document.documentElement).not.toHaveClass('light');
        expect(localStorage.getItem('v1simple:theme')).toBe('amethyst');
        expect(localStorage.getItem('v1simple:colorMode')).toBe('dark');

        unmount();
    });

    it('falls back to amethyst and dark for invalid stored appearance values', async () => {
        localStorage.setItem('v1simple:theme', 'unknown');
        localStorage.setItem('v1simple:colorMode', 'sepia');
        document.documentElement.dataset.theme = 'unknown';
        document.documentElement.className = 'light';
        installLayoutFetch();

        const { unmount } = renderLayout();

        await waitFor(() => {
            expect(document.documentElement).toHaveAttribute('data-theme', 'amethyst');
            expect(document.documentElement).toHaveClass('dark');
        });
        expect(localStorage.getItem('v1simple:theme')).toBe('amethyst');
        expect(localStorage.getItem('v1simple:colorMode')).toBe('dark');

        unmount();
    });

    it('selects and persists a color theme through the accessible controls', async () => {
        installLayoutFetch();
        const { unmount } = renderLayout();

        await fireEvent.click(screen.getAllByRole('button', { name: 'Use Ocean theme' })[0]);

        expect(document.documentElement).toHaveAttribute('data-theme', 'ocean');
        expect(localStorage.getItem('v1simple:theme')).toBe('ocean');
        expect(
            screen.getAllByRole('button', { name: 'Use Ocean theme' }).every((button) =>
                button.getAttribute('aria-pressed') === 'true'
            )
        ).toBe(true);

        unmount();
    });

    it('toggles and persists light and dark mode', async () => {
        installLayoutFetch();
        const { unmount } = renderLayout();

        await fireEvent.click(screen.getByRole('button', { name: 'Use light web appearance' }));

        expect(document.documentElement).toHaveClass('light');
        expect(document.documentElement).not.toHaveClass('dark');
        expect(document.documentElement.style.colorScheme).toBe('light');
        expect(localStorage.getItem('v1simple:colorMode')).toBe('light');
        expect(screen.getByRole('button', { name: 'Use dark web appearance' })).toBeInTheDocument();

        unmount();
    });

    it('restores the selected theme and mode when the layout reloads', async () => {
        installLayoutFetch();
        const first = renderLayout();
        await fireEvent.click(screen.getAllByRole('button', { name: 'Use Forest theme' })[0]);
        await fireEvent.click(screen.getByRole('button', { name: 'Use light web appearance' }));
        first.unmount();

        document.documentElement.dataset.theme = 'amethyst';
        document.documentElement.className = 'dark';
        document.documentElement.style.colorScheme = 'dark';

        const second = renderLayout();
        await waitFor(() => {
            expect(document.documentElement).toHaveAttribute('data-theme', 'forest');
            expect(document.documentElement).toHaveClass('light');
        });
        expect(localStorage.getItem('v1simple:theme')).toBe('forest');
        expect(localStorage.getItem('v1simple:colorMode')).toBe('light');

        second.unmount();
    });

    it('provides modal mobile navigation with focus, escape, backdrop, and navigation close semantics', async () => {
        installFetchMock(
            [{ method: 'GET', match: '/api/device/settings', respond: jsonResponse({}) }],
            jsonResponse({})
        );
        const { unmount } = renderLayout();
        const preventAnchorNavigation = (event) => {
            if (event.target?.closest?.('a')) event.preventDefault();
        };
        document.addEventListener('click', preventAnchorNavigation, { capture: true });

        const menuButton = screen.getByRole('button', { name: /open navigation menu/i });
        expect(menuButton).toHaveAttribute('aria-expanded', 'false');
        expect(menuButton).toHaveAttribute('aria-controls', 'mobile-navigation-drawer');
        await fireEvent.click(menuButton);
        expect(menuButton).toHaveAttribute('aria-expanded', 'true');
        const drawer = screen.getByRole('dialog', { name: 'Main navigation' });
        expect(drawer).toHaveAttribute('aria-modal', 'true');
        await waitFor(() => expect(screen.getAllByRole('button', { name: /close navigation menu/i })[1]).toHaveFocus());
        expect(document.body.style.overflow).toBe('hidden');

        await fireEvent.keyDown(drawer, { key: 'Escape' });
        expect(menuButton).toHaveAttribute('aria-expanded', 'false');
        await waitFor(() => expect(menuButton).toHaveFocus());

        await fireEvent.click(menuButton);
        await fireEvent.click(screen.getByRole('dialog', { name: 'Main navigation' }).querySelector('a[href="/settings"]'));
        expect(menuButton).toHaveAttribute('aria-expanded', 'false');

        await fireEvent.click(menuButton);
        await fireEvent.click(screen.getAllByRole('button', { name: /close navigation menu/i })[0]);
        expect(menuButton).toHaveAttribute('aria-expanded', 'false');
        expect(document.body.style.overflow).toBe('');

        document.removeEventListener('click', preventAnchorNavigation, { capture: true });
        unmount();
    });

    it('persists desktop sidebar collapse state across remounts', async () => {
        installFetchMock(
            [{ method: 'GET', match: '/api/device/settings', respond: jsonResponse({}) }],
            jsonResponse({})
        );
        const first = renderLayout();
        await fireEvent.click(screen.getByRole('button', { name: 'Collapse sidebar' }));
        expect(localStorage.getItem('v1simple:sidebarCollapsed')).toBe('1');
        expect(screen.getByRole('button', { name: 'Expand sidebar' })).toBeInTheDocument();
        first.unmount();

        const second = renderLayout();
        expect(await screen.findByRole('button', { name: 'Expand sidebar' })).toBeInTheDocument();
        second.unmount();
    });

    it('closes mobile navigation at the desktop breakpoint and restores workspace interaction', async () => {
        installLayoutFetch();
        setPath('/colors');
        document.body.style.overflow = 'scroll';
        const { container, unmount } = renderLayout();
        try {
            const menu = screen.getByRole('button', { name: /open navigation menu/i });
            const workspace = container.querySelector('.shell-workspace');
            const desktopLink = container.querySelector('.desktop-sidebar a[aria-current="page"]');
            await fireEvent.click(screen.getByRole('button', { name: 'Collapse sidebar' }));
            await fireEvent.click(menu);
            expect(workspace).toHaveProperty('inert', true);
            expect(document.body.style.overflow).toBe('hidden');

            desktopMedia.change(true);
            await waitFor(() => expect(menu).toHaveAttribute('aria-expanded', 'false'));
            expect(workspace).toHaveProperty('inert', false);
            expect(document.body.style.overflow).toBe('scroll');
            await waitFor(() => expect(desktopLink).toHaveFocus());
            expect(localStorage.getItem('v1simple:sidebarCollapsed')).toBe('1');
            expect(container.querySelector('.desktop-sidebar')).toHaveClass('collapsed');

            desktopMedia.change(false);
            await tick();
            expect(menu).toHaveAttribute('aria-expanded', 'false');
            await fireEvent.click(menu);
            expect(menu).toHaveAttribute('aria-expanded', 'true');
            desktopMedia.change(true);
            await waitFor(() => expect(workspace).toHaveProperty('inert', false));
        } finally {
            unmount();
            document.body.style.overflow = '';
        }
    });

    it('removes its breakpoint listener and restores overflow when an open drawer unmounts', async () => {
        installLayoutFetch();
        document.body.style.overflow = 'auto';
        const { unmount } = renderLayout();
        await fireEvent.click(screen.getByRole('button', { name: /open navigation menu/i }));
        const listener = desktopMedia.addEventListener.mock.calls[0]?.[1];
        unmount();
        expect(document.body.style.overflow).toBe('auto');
        document.body.style.overflow = '';
        expect(listener).toBeTypeOf('function');
        expect(desktopMedia.removeEventListener).toHaveBeenCalledWith('change', listener);
    });

    it('keeps desktop startup closed without moving focus and preserves the collapse preference', async () => {
        installLayoutFetch();
        desktopMedia.matches = true;
        localStorage.setItem('v1simple:sidebarCollapsed', '1');
        const { container, unmount } = renderLayout();
        await tick();
        expect(window.matchMedia).toHaveBeenCalledWith('(min-width: 48rem)');
        expect(container.querySelector('.shell-workspace')).toHaveProperty('inert', false);
        expect(container.querySelector('.desktop-sidebar')).toHaveClass('collapsed');
        expect(document.activeElement).toBe(document.body);
        unmount();
    });

    it('does not focus a hidden drawer when desktop takes over before opening focus settles', async () => {
        installLayoutFetch();
        const { container, unmount } = renderLayout();
        const close = container.querySelector('.mobile-drawer-head button');
        const closeFocus = vi.spyOn(close, 'focus');
        flushSync(() => screen.getByRole('button', { name: /open navigation menu/i }).click());
        flushSync(() => desktopMedia.change(true));
        await tick();
        expect(closeFocus).not.toHaveBeenCalled();
        await waitFor(() => expect(container.querySelector('.desktop-sidebar a[aria-current="page"]')).toHaveFocus());
        unmount();
    });

    it('keeps focus in a rapidly reopened mobile drawer and wraps Tab normally', async () => {
        installLayoutFetch();
        const { container, unmount } = renderLayout();
        const menu = screen.getByRole('button', { name: /open navigation menu/i });
        await fireEvent.click(menu);
        const drawer = screen.getByRole('dialog', { name: 'Main navigation' });
        const menuFocus = vi.spyOn(menu, 'focus');
        flushSync(() => drawer.dispatchEvent(new KeyboardEvent('keydown', { key: 'Escape', bubbles: true })));
        flushSync(() => menu.click());
        await tick();
        expect(menuFocus).not.toHaveBeenCalled();
        await waitFor(() => expect(container.querySelector('.mobile-drawer-head button')).toHaveFocus());
        const first = drawer.querySelector('a[href]');
        const last = drawer.querySelector('a[href="/settings"]');
        last.focus();
        await fireEvent.keyDown(drawer, { key: 'Tab' });
        expect(first).toHaveFocus();
        await fireEvent.keyDown(drawer, { key: 'Tab', shiftKey: true });
        expect(last).toHaveFocus();
        unmount();
    });

    it('shows and dismisses the default-password warning', async () => {
        vi.useFakeTimers();
        installFetchMock(
            [
                {
                    method: 'GET',
                    match: '/api/device/settings',
                    respond: jsonResponse({ isDefaultPassword: true })
                }
            ],
            jsonResponse({})
        );
        const { unmount } = renderLayout();

        await vi.advanceTimersByTimeAsync(700);
        const alert = await screen.findByRole('alert');
        expect(alert).toHaveTextContent('Default Password Detected');

        await fireEvent.click(screen.getByRole('button', { name: /dismiss warning/i }));
        await waitFor(() => expect(screen.queryByRole('alert')).not.toBeInTheDocument());
        expect(sessionStorage.getItem('passwordWarningDismissed')).toBe('true');

        unmount();
    });

    it.each([true, false])('waits for a verified proxy rename before Exit (readback matches: %s)', async (matches) => {
        let stored = 'V1-Proxy';
        let finishWrite;
        const writeReleased = new Promise((resolve) => { finishWrite = resolve; });
        const reboot = vi.fn(() => jsonResponse({ success: true }));
        const settings = { proxy_ble: true, proxy_display_label: 'PROXY' };
        installFixtureFetchMock('frontend_core_routes', [
            { method: 'GET', match: '/api/status', respond: jsonResponse({ maintenanceBoot: true, wifi: {} }) },
            { method: 'GET', match: '/api/obd/config', respond: jsonResponse({ enabled: false }) },
            { method: 'GET', match: '/api/device/settings', respond: () => jsonResponse({ ...settings, proxy_name: stored }) },
            { method: 'POST', match: '/api/device/settings', respond: async ({ init }) => {
                const name = init.body.get('proxy_name');
                await writeReleased;
                if (matches) stored = name;
                return jsonResponse({ success: true });
            } },
            { method: 'POST', match: '/api/system/reboot-normal', respond: reboot }
        ]);
        const layout = renderLayout();
        const dashboard = render(Dashboard);
        try {
            await waitFor(() => expect(screen.getByRole('button', { name: 'Save proxy name' })).toBeEnabled());
            await fireEvent.input(screen.getByLabelText('Proxy Name'), { target: { value: 'Car-A' } });
            await fireEvent.click(screen.getByRole('button', { name: 'Save proxy name' }));
            await fireEvent.click(screen.getByRole('button', { name: 'Exit maintenance' }));
            expect(reboot).not.toHaveBeenCalled();
            finishWrite();
            if (matches) {
                await waitFor(() => expect(reboot).toHaveBeenCalledTimes(1));
                expect(stored).toBe('Car-A');
            } else {
                await screen.findByText('The device reports a different proxy name.');
                await waitFor(() => expect(screen.getByRole('button', { name: 'Exit maintenance' })).toBeEnabled());
                expect(reboot).not.toHaveBeenCalled();
            }
        } finally {
            finishWrite();
            dashboard.unmount();
            layout.unmount();
        }
    });

    it.each([true, false])('finishes the OBD toggle before Exit (confirmed: %s)', async (confirmed) => {
        const endpoint = '/api/obd/config';
        const initial = fixtures.scenarios.obd_config_invalid_value['GET /api/obd/config'][0].body;
        const receipt = Promise.withResolvers();
        const readback = Promise.withResolvers();
        const write = vi.fn(() => receipt.promise);
        const readSaved = vi.fn(() => readback.promise);
        const reboot = vi.fn(() => jsonResponse({ success: true }));
        installFixtureFetchMock('frontend_core_routes', [
            { method: 'GET', match: '/api/status', respond: jsonResponse({ maintenanceBoot: true, wifi: {} }) },
            { method: 'GET', match: '/api/obd/devices', respond: jsonResponse({ devices: [] }) },
            { method: 'GET', match: endpoint, respond: () => write.mock.calls.length ? readSaved() : jsonResponse(initial) },
            { method: 'POST', match: endpoint, respond: write },
            { method: 'POST', match: '/api/system/reboot-normal', respond: reboot }
        ]);
        renderLayout();
        render(ObdPage);
        try {
            await fireEvent.click(await screen.findByRole('checkbox', { name: /enable obd/i }));
            expect(JSON.parse(write.mock.calls[0][0].init.body)).toEqual({ enabled: false });
            await fireEvent.click(screen.getByRole('button', { name: 'Exit maintenance' }));
            expect(reboot).not.toHaveBeenCalled();
            receipt.resolve(jsonResponse({ success: true }));
            await waitFor(() => expect(readSaved).toHaveBeenCalledOnce());
            expect(reboot).not.toHaveBeenCalled();
            readback.resolve(jsonResponse({ ...initial, enabled: !confirmed }));
            if (confirmed) {
                await waitFor(() => expect(reboot).toHaveBeenCalledOnce());
            } else {
                await screen.findByText(/Save could not be confirmed/);
                expect(reboot).not.toHaveBeenCalled();
            }
        } finally {
            receipt.resolve(jsonResponse({ success: true }));
            readback.resolve(jsonResponse(initial));
        }
    });

    it('keeps a newer audio edit unsaved until its own write and readback, including on Exit', async () => {
        const baseline = fixtures.scenarios.audio_settings_success['GET /api/audio/settings'][0].body;
        const gate = Promise.withResolvers();
        const confirm = vi.spyOn(window, 'confirm').mockReturnValue(false);
        const reboot = vi.fn(() => jsonResponse({ success: true }));
        let voiceVolume = baseline.voiceVolume;
        const writes = [];
        installFixtureFetchMock('frontend_core_routes', [
            { method: 'GET', match: '/api/status', respond: jsonResponse({ maintenanceBoot: true, wifi: {} }) },
            { method: 'GET', match: '/api/audio/settings', respond: () => jsonResponse({ ...baseline, voiceVolume }) },
            { method: 'POST', match: '/api/audio/settings', respond: async ({ init }) => {
                const value = Number(init.body.get('voiceVolume'));
                writes.push(value);
                await gate.promise;
                voiceVolume = value;
                return jsonResponse({ success: true });
            } },
            { method: 'POST', match: '/api/system/reboot-normal', respond: reboot }
        ]);
        renderLayout();
        render(AudioPage);
        const slider = await screen.findByRole('slider', { name: /^volume level/i });
        const save = () => screen.getByRole('button', { name: 'Save Audio Settings' });
        const exit = () => screen.getByRole('button', { name: 'Exit maintenance' });
        try {
            await fireEvent.input(slider, { target: { value: '0' } });
            await fireEvent.click(save());
            await fireEvent.input(slider, { target: { value: '35' } });
            await fireEvent.click(exit());
        } finally {
            gate.resolve();
        }
        await waitFor(() => expect(confirm).toHaveBeenCalledWith(expect.stringMatching(/unsaved audio/i)));
        expect(reboot).not.toHaveBeenCalled();
        expect(voiceVolume).toBe(0);
        expect(screen.getByRole('slider', { name: /^volume level/i })).toHaveValue('35');
        expect(screen.getByText('Unsaved audio changes.')).toBeInTheDocument();
        expect(screen.queryByText('Audio settings saved!')).not.toBeInTheDocument();
        await fireEvent.click(save());
        await screen.findByText('Audio settings saved!');
        expect(writes).toEqual([0, 35]);
        expect(voiceVolume).toBe(35);
        expect(save()).toBeDisabled();
        await fireEvent.click(exit());
        await waitFor(() => expect(reboot).toHaveBeenCalledOnce());
        expect(confirm).toHaveBeenCalledOnce();
    });

    it.each([0, 72])('waits for the saved speaker volume before Exit (device reads back %i)', async (volume) => {
        const baseline = fixtures.scenarios.audio_settings_success['GET /api/audio/settings'][0].body;
        const acknowledgement = Promise.withResolvers();
        const readback = Promise.withResolvers();
        const reboot = vi.fn(() => jsonResponse({ success: true }));
        const write = vi.fn(() => acknowledgement.promise);
        const readSavedVolume = vi.fn(() => readback.promise);
        installFixtureFetchMock('frontend_core_routes', [
            { method: 'GET', match: '/api/status', respond: jsonResponse({ maintenanceBoot: true, wifi: {} }) },
            { method: 'GET', match: '/api/audio/settings', respond: () =>
                write.mock.calls.length ? readSavedVolume() : jsonResponse(baseline) },
            { method: 'POST', match: '/api/audio/settings', respond: write },
            { method: 'POST', match: '/api/system/reboot-normal', respond: reboot }
        ]);
        renderLayout();
        render(AudioPage);
        try {
            const slider = await screen.findByRole('slider', { name: /^volume level/i });
            await fireEvent.input(slider, { target: { value: '0' } });
            await fireEvent.click(screen.getByRole('button', { name: 'Save Audio Settings' }));
            expect(write.mock.calls[0][0].init.body.get('voiceVolume')).toBe('0');
            await fireEvent.click(screen.getByRole('button', { name: 'Exit maintenance' }));
            expect(reboot).not.toHaveBeenCalled();
            acknowledgement.resolve(jsonResponse({ success: true }));
            await waitFor(() => expect(readSavedVolume).toHaveBeenCalledOnce());
            expect(reboot).not.toHaveBeenCalled();
            readback.resolve(jsonResponse({ ...baseline, voiceVolume: volume }));
            if (volume === 0) {
                await waitFor(() => expect(reboot).toHaveBeenCalledTimes(1));
            } else {
                await screen.findByText(/Save could not be confirmed/);
                expect(screen.getByRole('button', { name: 'Exit maintenance' })).toBeEnabled();
                expect(reboot).not.toHaveBeenCalled();
            }
        } finally {
            acknowledgement.resolve(jsonResponse({ success: true }));
            readback.resolve(jsonResponse(baseline));
        }
    });

    it.each([
        ['brightness', true], ['brightness', false],
        ['quiet screen', true], ['quiet screen', false],
        ['reset', true], ['reset', false]
    ])('waits for %s before Exit (confirmed: %s)', async (action, confirmed) => {
        const display = fixtures.scenarios.display_colors_success['GET /api/display/settings'][0].body;
        const quiet = action === 'quiet screen';
        const endpoint = quiet ? '/api/quiet/settings' : '/api/display/settings';
        const acknowledgement = Promise.withResolvers();
        const readback = Promise.withResolvers();
        const write = vi.fn(() => acknowledgement.promise);
        const readSaved = vi.fn(() => readback.promise);
        const reboot = vi.fn(() => jsonResponse({ success: true }));
        vi.stubGlobal('confirm', () => true);
        installFixtureFetchMock(['frontend_core_routes', 'display_colors_success', 'quiet_settings_success'], [
            { method: 'GET', match: '/api/status', respond: jsonResponse({ maintenanceBoot: true, wifi: {} }) },
            { method: 'GET', match: '/api/device/settings', respond: jsonResponse({}) },
            { method: 'GET', match: endpoint, respond: () => write.mock.calls.length
                ? readSaved() : jsonResponse(quiet ? { stealthEnabled: false } : display) },
            { method: 'POST', match: action === 'reset' ? endpoint + '/reset' : endpoint, respond: write },
            { method: 'POST', match: '/api/system/reboot-normal', respond: reboot }
        ]);
        renderLayout();
        render(DisplayPage);
        try {
            if (quiet) {
                await fireEvent.click(await screen.findByRole('checkbox', { name: /quiet screen between alerts/i }));
            } else if (action === 'brightness') {
                await fireEvent.input(await screen.findByRole('slider', { name: 'Screen brightness' }), { target: { value: '40' } });
                await fireEvent.click(screen.getByRole('button', { name: 'Save display settings' }));
                expect(write.mock.calls[0][0].init.body.get('brightness')).toBe('40');
            } else {
                await fireEvent.click(await screen.findByRole('button', { name: 'Reset Defaults' }));
            }
            expect(write).toHaveBeenCalledOnce();
            await fireEvent.click(screen.getByRole('button', { name: 'Exit maintenance' }));
            expect(reboot).not.toHaveBeenCalled();
            acknowledgement.resolve(jsonResponse({ success: true }));
            await waitFor(() => expect(readSaved).toHaveBeenCalledOnce());
            expect(reboot).not.toHaveBeenCalled();
            if (quiet) readback.resolve(jsonResponse({ stealthEnabled: confirmed }));
            else if (action === 'brightness') readback.resolve(jsonResponse({ ...display, brightness: confirmed ? 40 : 75 }));
            else readback.resolve(confirmed ? jsonResponse(display) : jsonResponse({}, 503));
            if (confirmed) {
                await waitFor(() => expect(reboot).toHaveBeenCalledOnce());
            } else {
                await screen.findByText(/Save could not be confirmed/);
                expect(reboot).not.toHaveBeenCalled();
            }
        } finally {
            acknowledgement.resolve(jsonResponse({ success: true }));
            readback.resolve(jsonResponse({}));
        }
    });

    describe.each(['save slot', 'set as default'])('Auto-Push %s followed by Exit', (action) => {
        it.each(['confirmed', 'old value', 'rejected', 'lost reply', 'unreadable'])('%s', async (outcome) => {
            const slots = slotCatalog();
            Object.assign(slots.slots[0], {
                name: 'DEFAULT', color: 0x400a, volumeConfigured: false, darkModeConfigured: false
            });
            const acknowledgement = Promise.withResolvers();
            const readback = Promise.withResolvers();
            const post = vi.fn(() => acknowledgement.promise);
            const reload = vi.fn(() => readback.promise);
            const reboot = vi.fn(() => jsonResponse({ success: true }));
            const apply = vi.fn();
            installFixtureFetchMock(['frontend_core_routes', 'autopush_routes', 'v1_profile_routes'], [
                { method: 'GET', match: '/api/status', respond: jsonResponse({ maintenanceBoot: true, wifi: {} }) },
                { method: 'GET', match: '/api/device/settings', respond: jsonResponse({}) },
                { method: 'GET', match: '/api/autopush/slots', respond: () =>
                    post.mock.calls.length ? reload() : jsonResponse(slots) },
                { method: 'POST', match: action === 'save slot' ? '/api/autopush/slot' : '/api/autopush/activate', respond: post },
                { method: 'POST', match: '/api/autopush/push', respond: apply },
                { method: 'POST', match: '/api/system/reboot-normal', respond: reboot }
            ]);
            renderLayout();
            render(AutoPush);
            try {
                await screen.findByText('Highway');
                if (action === 'save slot') {
                    await fireEvent.click(screen.getAllByRole('button', { name: 'Edit' })[0]);
                    await fireEvent.input(screen.getByLabelText('Alert persistence value (seconds)'), { target: { value: '5' } });
                    await fireEvent.click(screen.getByRole('button', { name: 'Save slot' }));
                    expect(post.mock.calls[0][0].init.body.get('alertPersist')).toBe('5');
                } else {
                    await fireEvent.click(screen.getAllByRole('button', { name: 'Set as default' })[0]);
                    expect(post.mock.calls[0][0].init.body.get('slot')).toBe('0');
                }
                await fireEvent.click(screen.getByRole('button', { name: 'Exit maintenance' }));
                expect(reboot).not.toHaveBeenCalled();
                if (outcome === 'lost reply') acknowledgement.reject(new Error('POST reply lost after commit'));
                else acknowledgement.resolve(outcome === 'rejected' ? jsonResponse({}, 409) : jsonResponse({ success: true }));
                if (outcome !== 'rejected') {
                    await waitFor(() => expect(reload).toHaveBeenCalledOnce());
                    expect(reboot).not.toHaveBeenCalled();
                    if (outcome !== 'old value') {
                        slots.slots[0].alertPersist = 5;
                        slots.activeSlot = 0;
                    }
                    readback.resolve(outcome === 'unreadable' ? jsonResponse({}, 503) : jsonResponse(slots));
                }
                if (outcome === 'confirmed') {
                    await waitFor(() => expect(reboot).toHaveBeenCalledOnce());
                } else {
                    await screen.findByText(/Save could not be confirmed/);
                    expect(reboot).not.toHaveBeenCalled();
                }
                expect(post).toHaveBeenCalledOnce();
                expect(apply).not.toHaveBeenCalled();
            } finally {
                acknowledgement.resolve(jsonResponse({ success: true }));
                readback.resolve(jsonResponse(slots));
            }
        });
    });

    it('leaves the intentional detector reboot to Apply to V1 when Exit is also tapped', async () => {
        const slots = slotCatalog();
        const reply = Promise.withResolvers();
        const apply = vi.fn(() => reply.promise);
        const reboot = vi.fn(() => jsonResponse({ success: true }));
        installFixtureFetchMock(['frontend_core_routes', 'autopush_routes', 'v1_profile_routes'], [
            { method: 'GET', match: '/api/status', respond: jsonResponse({ maintenanceBoot: true, wifi: {} }) },
            { method: 'GET', match: '/api/device/settings', respond: jsonResponse({}) },
            { method: 'GET', match: '/api/autopush/slots', respond: jsonResponse(slots) },
            { method: 'POST', match: '/api/autopush/push', respond: apply },
            { method: 'POST', match: '/api/system/reboot-normal', respond: reboot }
        ]);
        renderLayout();
        render(AutoPush);
        try {
            const button = (await screen.findAllByRole('button', { name: 'Apply to V1' }))[0];
            await waitFor(() => expect(button).toBeEnabled());
            await fireEvent.click(button);
            expect(apply.mock.calls[0][0].init.body.get('slot')).toBe('0');
            await fireEvent.click(screen.getByRole('button', { name: 'Exit maintenance' }));
            expect(reboot).not.toHaveBeenCalled();
            reply.resolve(jsonResponse({ success: true, queued: true, operationId: 42,
                state: 'pending_normal_boot', rebooting: true, target: 'normal' }, 202));
            await screen.findByText(/Slot 1 queued as operation 42/);
            expect(apply).toHaveBeenCalledOnce();
            expect(reboot).not.toHaveBeenCalled();
        } finally { reply.resolve(jsonResponse({}, 409)); }
    });

    it.each([true, false])('waits for the saved auto-shutdown time before Exit (confirmed: %s)', async (confirmed) => {
        const before = { ap_ssid: 'V1-Simple', ap_password: '', autoPowerOffMinutes: 10, apTimeoutMinutes: 0 };
        const acknowledgement = Promise.withResolvers();
        const readback = Promise.withResolvers();
        const post = vi.fn(() => acknowledgement.promise);
        const reload = vi.fn(() => readback.promise);
        const reboot = vi.fn(() => jsonResponse({ success: true }));
        installFixtureFetchMock('frontend_core_routes', [
            { method: 'GET', match: '/api/status', respond: jsonResponse({ maintenanceBoot: true, wifi: {} }) },
            { method: 'GET', match: '/api/device/settings', respond: () =>
                post.mock.calls.length ? reload() : jsonResponse(before) },
            { method: 'POST', match: '/api/device/settings', respond: post },
            { method: 'POST', match: '/api/system/reboot-normal', respond: reboot }
        ]);
        renderLayout();
        render(SettingsPage);
        try {
            const save = await screen.findByRole('button', { name: 'Save Settings' });
            await waitFor(() => expect(save).toBeEnabled());
            await fireEvent.input(screen.getByLabelText(/Minutes after disconnect/), { target: { value: '15' } });
            await fireEvent.click(save);
            expect(post.mock.calls[0][0].init.body.get('autoPowerOffMinutes')).toBe('15');
            await fireEvent.click(screen.getByRole('button', { name: 'Exit maintenance' }));
            expect(reboot).not.toHaveBeenCalled();
            acknowledgement.resolve(jsonResponse({ success: true }));
            await waitFor(() => expect(reload).toHaveBeenCalledOnce());
            expect(reboot).not.toHaveBeenCalled();
            readback.resolve(jsonResponse({ ...before, autoPowerOffMinutes: confirmed ? 15 : 10 }));
            if (confirmed) await waitFor(() => expect(reboot).toHaveBeenCalledOnce());
            else {
                await screen.findByText(/Save could not be confirmed/);
                expect(reboot).not.toHaveBeenCalled();
            }
        } finally {
            acknowledgement.resolve(jsonResponse({ success: true }));
            readback.resolve(jsonResponse(before));
        }
    });

    it('lets a backup finish before the driver requests normal reboot', async () => {
        const reply = Promise.withResolvers();
        const backup = vi.fn(() => reply.promise);
        const reboot = vi.fn(() => jsonResponse({ success: true }));
        installFixtureFetchMock('frontend_core_routes', [
            { method: 'GET', match: '/api/status', respond: jsonResponse({ maintenanceBoot: true, wifi: {} }) },
            { method: 'GET', match: '/api/device/settings', respond: jsonResponse({
                ap_ssid: 'V1-Simple', ap_password: '', autoPowerOffMinutes: 0, apTimeoutMinutes: 0
            }) },
            { method: 'POST', match: '/api/settings/backup-now', respond: backup },
            { method: 'POST', match: '/api/system/reboot-normal', respond: reboot }
        ]);
        renderLayout();
        render(SettingsPage);
        try {
            await fireEvent.click(await screen.findByRole('button', { name: 'Backup to SD Now' }));
            expect(backup).toHaveBeenCalledOnce();
            const exit = screen.getByRole('button', { name: 'Exit maintenance' });
            await fireEvent.click(exit);
            expect(reboot).not.toHaveBeenCalled();
            await screen.findByText(/device operation is in progress/i);
            reply.resolve(jsonResponse({ success: true, message: 'Backup saved to SD card.' }));
            await screen.findByText('Backup saved to SD card.');
            expect(reboot).not.toHaveBeenCalled();
            await fireEvent.click(exit);
            await waitFor(() => expect(reboot).toHaveBeenCalledOnce());
        } finally { reply.resolve(jsonResponse({ success: true })); }
    });

    it('shows the maintenance deadline and can request a normal reboot', async () => {
        const fetchMock = installFixtureFetchMock('frontend_core_routes', [
            {
                method: 'GET',
                match: '/api/status',
                respond: jsonResponse({
                    maintenanceBoot: true,
                    maintenanceBootUptimeMs: 125000,
                    maintenanceBootTimeoutMs: 600000
                })
            },
            {
                method: 'GET',
                match: '/api/device/settings',
                respond: jsonResponse({})
            }
        ]);
        const { unmount } = renderLayout();

        const status = await screen.findByRole('status');
        await waitFor(() => expect(status).toHaveTextContent('Maintenance · 7m 55s'));
        expect(status).toHaveTextContent('Activity keeps the 10-minute idle window alive automatically');

        await fireEvent.click(screen.getByRole('button', { name: 'Exit maintenance' }));

        await waitFor(() => {
            expect(
                fetchMock.mock.calls.some(
                    ([url, init]) =>
                        url === '/api/system/reboot-normal' &&
                        init?.method === 'POST' &&
                        init?.headers?.['X-V1Simple-Request'] === 'maintenance-ui'
                )
            ).toBe(true);
        });
        expect(await screen.findByText(/Reboot requested/)).toBeInTheDocument();
        expect(screen.getByRole('button', { name: 'Rebooting…' })).toBeDisabled();

        unmount();
    });

    it('surfaces a maintenance exit failure and allows retry', async () => {
        installFetchMock(
            [
                {
                    method: 'GET',
                    match: '/api/status',
                    respond: jsonResponse({
                        maintenanceBoot: true,
                        maintenanceBootUptimeMs: 570000,
                        maintenanceBootTimeoutMs: 600000
                    })
                },
                {
                    method: 'GET',
                    match: '/api/device/settings',
                    respond: jsonResponse({})
                },
                {
                    method: 'POST',
                    match: '/api/system/reboot-normal',
                    respond: jsonResponse({ error: 'restart unavailable' }, 503)
                }
            ],
            jsonResponse({})
        );
        const { unmount } = renderLayout();

        const status = await screen.findByRole('status');
        await waitFor(() => expect(status).toHaveTextContent('Maintenance · 0m 30s'));
        await fireEvent.click(screen.getByRole('button', { name: 'Exit maintenance' }));

        await waitFor(() =>
            expect(status).toHaveTextContent('Could not exit maintenance: restart unavailable')
        );
        expect(screen.getByRole('button', { name: 'Exit maintenance' })).toBeEnabled();

        unmount();
    });

    it('shows maintenance hostname and active AP/STA addresses in the sidebar footer', async () => {
        installFetchMock(
            [
                {
                    method: 'GET',
                    match: '/api/status',
                    respond: jsonResponse({
                        maintenanceBoot: true,
                        maintenanceBootUptimeMs: 1000,
                        maintenanceBootTimeoutMs: 600000,
                        device: { hostname: 'garage-v1' },
                        wifi: {
                            sta_connected: true,
                            sta_ip: '192.168.1.23',
                            ap_active: true,
                            ap_ip: '192.168.35.5'
                        }
                    })
                },
                { method: 'GET', match: '/api/device/settings', respond: jsonResponse({}) }
            ],
            jsonResponse({})
        );
        const { unmount } = renderLayout();

        await waitFor(() => expect(screen.getAllByText('garage-v1').length).toBeGreaterThan(0));
        expect(screen.getAllByText('STA 192.168.1.23 · AP 192.168.35.5').length).toBeGreaterThan(0);
        expect(screen.getAllByText('Maintenance session').length).toBeGreaterThan(0);

        unmount();
    });
});
