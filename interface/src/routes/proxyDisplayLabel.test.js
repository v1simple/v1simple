import { fireEvent, render, screen, waitFor, within } from '@testing-library/svelte';
import { afterEach, describe, expect, it, vi } from 'vitest';
import { refreshDeviceSettings } from '#lib/stores/deviceSettings.svelte.js';
import { installFetchMock, jsonResponse } from '../test/fetch-mock.js';
import Page from './+page.svelte';

const SETTINGS = '/api/device/settings';

function installDashboard(initialLabel, { read, write, obdStatus = 200 } = {}) {
    const device = { proxy_ble: false, proxy_name: 'Road Proxy', proxy_display_label: initialLabel };
    const get = vi.fn(() => read ? read(device) : jsonResponse(device));
    const post = vi.fn((request) => {
        if (write) return write(device, request);
        device.proxy_display_label = request.init.body.get('proxy_display_label');
        return jsonResponse({ success: true });
    });
    const fetchMock = installFetchMock([
        { method: 'GET', match: SETTINGS, respond: get },
        { method: 'POST', match: SETTINGS, respond: post },
        { method: 'GET', match: '/api/obd/config', respond: jsonResponse({ enabled: false }, obdStatus) },
        { method: 'GET', match: '/api/status', respond: jsonResponse({
            maintenanceBoot: true, wifi: { sta_connected: false, ap_active: true }
        }) }
    ]);
    return { device, fetchMock, get, post };
}

const input = () => screen.getByRole('textbox', { name: 'Proxy display label' });
const presets = () => screen.getByRole('combobox', { name: 'Proxy display label preset' });
const save = () => screen.getByRole('button', { name: 'Save proxy display label' });
const cancel = () => screen.getByRole('button', { name: 'Cancel' });
const retry = () => screen.getByRole('button', { name: 'Retry proxy display label' });

async function edit(label) {
    await fireEvent.input(input(), { target: { value: label } });
}

describe('Dashboard proxy display label', () => {
    afterEach(() => vi.restoreAllMocks());

    it('loads the default for older settings and lets any preset fill the same editable field', async () => {
        const initial = Promise.withResolvers();
        const { post } = installDashboard(undefined, { read: () => initial.promise });
        render(Page);

        expect(screen.getByText('Loading proxy display label…')).toBeInTheDocument();
        expect(input()).toBeDisabled();
        expect(save()).toBeDisabled();
        initial.resolve(jsonResponse({ proxy_ble: false, proxy_name: 'Road Proxy' }));
        await waitFor(() => expect(input()).toHaveValue('PROXY'));
        expect(within(presets()).getAllByRole('option').map((option) => option.value))
            .toEqual(['', 'PROXY', 'JBV1', 'DUKES', 'HWRDR', 'SPECTRE', 'V1COMP']);
        await fireEvent.change(presets(), { target: { value: 'DUKES' } });
        expect(input()).toHaveValue('DUKES');
        await edit('Dukes +');
        expect(presets()).toHaveValue('');
        await fireEvent.click(cancel());
        expect(input()).toHaveValue('PROXY');
        expect(presets()).toHaveValue('PROXY');
        expect(post).not.toHaveBeenCalled();
    });

    it('saves the trimmed custom label independently of mode and advertising name and resets to PROXY', async () => {
        const { device, fetchMock, post } = installDashboard('JBV1');
        const { unmount } = render(Page);
        await screen.findByText('Display only saved');
        await waitFor(() => expect(input()).toHaveValue('JBV1'));

        await fireEvent.click(screen.getByRole('button', { name: /^Proxy \/ App/ }));
        await fireEvent.input(screen.getByLabelText('Proxy Name'), { target: { value: 'Unsaved name' } });
        await edit('  Ab  D7!?  ');
        await fireEvent.click(save());
        await screen.findByText('Proxy display label saved as “Ab  D7!?”.', { normalizer: (value) => value });
        expect(input()).toHaveValue('Ab  D7!?');
        expect(Object.fromEntries(post.mock.calls[0][0].init.body)).toEqual({ proxy_display_label: 'Ab  D7!?' });
        expect(device).toEqual({ proxy_ble: false, proxy_name: 'Road Proxy', proxy_display_label: 'Ab  D7!?' });
        expect(screen.getByLabelText('Proxy Name')).toHaveValue('Unsaved name');
        expect(screen.getByText('Proxy / App pending save')).toBeInTheDocument();
        expect(fetchMock.mock.calls.filter(([, init]) => init?.method === 'POST')).toHaveLength(1);

        unmount();
        render(Page);
        await waitFor(() => expect(input()).toHaveValue('Ab  D7!?'));
        await edit('   ');
        await fireEvent.click(save());
        await screen.findByText('Proxy display label saved as “PROXY”.');
        expect(input()).toHaveValue('PROXY');
        expect(device.proxy_display_label).toBe('PROXY');
    });

    it('keeps invalid input editable and blocks saves for overlong or nonprintable labels', async () => {
        const { post } = installDashboard('PROXY');
        render(Page);
        await waitFor(() => expect(input()).toHaveValue('PROXY'));

        for (const invalid of ['123456789', 'Café', 'Road\t', 'V1\u2028']) {
            await edit(invalid);
            expect(input()).toHaveAttribute('aria-invalid', 'true');
            expect(save()).toBeDisabled();
            expect(screen.getByText(/Use only printable ASCII/)).toBeInTheDocument();
        }
        expect(post).not.toHaveBeenCalled();
        await edit('12345678');
        expect(input()).toHaveAttribute('aria-invalid', 'false');
        expect(save()).toBeEnabled();
    });

    it('retries a failed label load independently of an unavailable OBD settings read', async () => {
        let readFails = true;
        installDashboard('HWRDR', {
            read: (device) => readFails ? jsonResponse({}, 503) : jsonResponse(device),
            obdStatus: 503
        });
        vi.spyOn(console, 'error').mockImplementation(() => {});
        render(Page);

        await screen.findByText('Failed to load the proxy display label.');
        expect(input()).toBeDisabled();
        readFails = false;
        await fireEvent.click(retry());
        await waitFor(() => expect(input()).toHaveValue('HWRDR'));
        expect(screen.getByRole('button', { name: 'Save operating mode' })).toBeDisabled();
        await edit('JBV1');
        expect(save()).toBeEnabled();
    });

    it('requires an explicit saved value on readback and retries only the read after a lost write response', async () => {
        let requiresReadback = false;
        let hideLabel = true;
        const { post } = installDashboard('SPECTRE', {
            read: (device) => jsonResponse({
                ...device,
                proxy_display_label: requiresReadback && hideLabel ? undefined : device.proxy_display_label
            }),
            write: (device, { init }) => {
                device.proxy_display_label = init.body.get('proxy_display_label');
                requiresReadback = true;
                throw new Error('Connection lost after write');
            }
        });
        render(Page);
        await waitFor(() => expect(input()).toHaveValue('SPECTRE'));
        await edit('  ');
        await fireEvent.click(save());

        await screen.findByText('Could not verify the saved proxy display label.');
        expect(input()).toHaveValue('  ');
        expect(save()).toBeDisabled();
        hideLabel = false;
        await fireEvent.click(retry());
        await screen.findByText('The device reports the submitted proxy display label “PROXY”.');
        expect(input()).toHaveValue('PROXY');
        expect(post).toHaveBeenCalledTimes(1);
    });

    it('keeps the draft when readback disagrees and Cancel restores the newly observed device value', async () => {
        installDashboard('HWRDR', {
            write: (device) => {
                device.proxy_display_label = 'SPECTRE';
                return jsonResponse({ success: true });
            }
        });
        render(Page);
        await waitFor(() => expect(input()).toHaveValue('HWRDR'));
        await edit(' My App ');
        await fireEvent.click(save());

        await screen.findByText('The device reports a different proxy display label, “SPECTRE”.');
        expect(input()).toHaveValue(' My App ');
        expect(save()).toBeEnabled();
        await fireEvent.click(cancel());
        expect(input()).toHaveValue('SPECTRE');
    });

    it('verifies against a fresh shared read and preserves a new raw draft typed during the save', async () => {
        const staleRead = Promise.withResolvers();
        const freshRead = Promise.withResolvers();
        let reading = false;
        let written = false;
        const { device, get, post } = installDashboard('PROXY', {
            read: (device) => {
                if (!reading) return jsonResponse(device);
                return written ? freshRead.promise : staleRead.promise;
            },
            write: (device, { init }) => {
                device.proxy_display_label = init.body.get('proxy_display_label');
                written = true;
                return jsonResponse({ success: true });
            }
        });
        render(Page);
        await waitFor(() => expect(input()).toHaveValue('PROXY'));
        reading = true;
        void refreshDeviceSettings();
        const callsBeforeSave = get.mock.calls.length;
        await edit('JBV1');
        await fireEvent.click(save());
        await waitFor(() => expect(post).toHaveBeenCalledOnce());
        expect(screen.getByText('Saving and verifying proxy display label…')).toBeInTheDocument();
        await edit(' dUkEs ');
        staleRead.resolve(jsonResponse({ ...device, proxy_display_label: 'PROXY' }));
        await waitFor(() => expect(get).toHaveBeenCalledTimes(callsBeforeSave + 1));
        freshRead.resolve(jsonResponse(device));

        await screen.findByText('Proxy display label saved as “JBV1”.');
        expect(input()).toHaveValue(' dUkEs ');
        expect(save()).toBeEnabled();
        await fireEvent.click(cancel());
        expect(input()).toHaveValue('JBV1');
    });
});
