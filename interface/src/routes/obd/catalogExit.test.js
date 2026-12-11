import { createRawSnippet } from 'svelte';
import { fireEvent, render, screen, waitFor } from '@testing-library/svelte';
import { describe, expect, it, vi } from 'vitest';

import { installFetchMock, jsonResponse } from '../../test/fetch-mock.js';
import fixtures from '../../test/fixtures/wifi-api.json';
import Layout from '../+layout.svelte';
import Obd from './+page.svelte';

vi.mock('$app/state', () => ({ page: { url: new URL('http://localhost/obd') } }));

const adapter = { address: '00:11:22:33:44:55', name: 'Truck', active: true };
const renamed = { ...adapter, name: 'Family car' };
const otherAdapter = { ...renamed, address: 'AA:BB:CC:DD:EE:FF' };

function setup(action) {
    vi.stubGlobal('matchMedia', () => ({ matches: false, addEventListener() {}, removeEventListener() {} }));
    const receipt = Promise.withResolvers();
    const readback = Promise.withResolvers();
    const write = vi.fn(() => receipt.promise);
    const readSaved = vi.fn(() => readback.promise);
    const reboot = vi.fn(() => jsonResponse({ success: true }));
    installFetchMock([
        { method: 'GET', match: '/api/status', respond: jsonResponse({ maintenanceBoot: true, wifi: {} }) },
        { method: 'GET', match: '/api/obd/config',
            respond: jsonResponse(fixtures.scenarios.obd_config_invalid_value['GET /api/obd/config'][0].body) },
        { method: 'GET', match: '/api/obd/devices',
            respond: () => write.mock.calls.length ? readSaved() : jsonResponse({ devices: [adapter] }) },
        { method: 'POST', match: action === 'forget' ? '/api/obd/forget' : '/api/obd/devices/name', respond: write },
        { method: 'POST', match: '/api/system/reboot-normal', respond: reboot }
    ], jsonResponse({}));
    render(Layout, { children: createRawSnippet(() => ({ render: () => '<div></div>' })) });
    render(Obd);
    return { receipt, readback, write, readSaved, reboot };
}

async function submit(action) {
    if (action === 'forget') {
        await fireEvent.click(await screen.findByRole('button', { name: 'Forget Device' }));
    } else {
        await fireEvent.click(await screen.findByRole('button', { name: 'Rename' }));
        const input = screen.getByDisplayValue(adapter.name);
        await fireEvent.input(input, { target: { value: renamed.name } });
        if (action === 'enter') await fireEvent.keyDown(input, { key: 'Enter' });
        else await fireEvent.click(screen.getByRole('button', { name: 'Save' }));
    }
}

describe('OBD adapter changes during maintenance exit', () => {
    it.each([
        ['click', [renamed], true],
        ['enter', [otherAdapter], false],
        ['forget', [], true],
        ['forget', [adapter], false]
    ])('waits for %s and its confirmed catalog (%j)', async (action, devices, confirmed) => {
        const { receipt, readback, write, readSaved, reboot } = setup(action);
        try {
            await submit(action);
            expect(write).toHaveBeenCalledOnce();
            if (action !== 'forget') {
                expect(write.mock.calls[0][0].init.body.get('address')).toBe(adapter.address);
                expect(write.mock.calls[0][0].init.body.get('name')).toBe(renamed.name);
            }
            await fireEvent.click(screen.getByRole('button', { name: 'Exit maintenance' }));
            expect(reboot).not.toHaveBeenCalled();
            receipt.resolve(jsonResponse({ success: true }));
            await waitFor(() => expect(readSaved).toHaveBeenCalledOnce());
            expect(reboot).not.toHaveBeenCalled();
            readback.resolve(jsonResponse({ devices }));
            if (confirmed) {
                await waitFor(() => expect(reboot).toHaveBeenCalledOnce());
            } else {
                await screen.findByText(/Save could not be confirmed/);
                expect(reboot).not.toHaveBeenCalled();
            }
        } finally {
            receipt.resolve(jsonResponse({ success: true }));
            readback.resolve(jsonResponse({ devices }));
        }
    });

    it.each(['forget', 'enter'])('keeps maintenance open when the %s acknowledgement is missing', async (action) => {
        const { receipt, readback, write, readSaved, reboot } = setup(action);
        await submit(action);
        await fireEvent.click(screen.getByRole('button', { name: 'Exit maintenance' }));
        if (action === 'forget') receipt.reject(new Error('connection lost'));
        else receipt.resolve(jsonResponse({ success: false }));
        await waitFor(() => expect(readSaved).toHaveBeenCalledOnce());
        readback.resolve(jsonResponse({ devices: action === 'forget' ? [] : [renamed] }));
        await screen.findByText(/Save could not be confirmed/);
        expect(reboot).not.toHaveBeenCalled();
        expect(write).toHaveBeenCalledOnce();
    });

    it('reports the old catalog name after an acknowledged rename reads back unchanged', async () => {
        const { receipt, readback, readSaved } = setup('click');
        await submit('click');
        receipt.resolve(jsonResponse({ success: true }));
        await waitFor(() => expect(readSaved).toHaveBeenCalledOnce());
        readback.resolve(jsonResponse({ devices: [adapter] }));
        await screen.findByText('The device reports the saved name as “Truck”.');
        expect(screen.queryByText('OBD device name saved.')).not.toBeInTheDocument();
        expect(screen.getByRole('textbox')).toHaveValue(renamed.name);
    });
});
