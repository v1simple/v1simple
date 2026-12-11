import { fireEvent, render, screen, waitFor, within } from '@testing-library/svelte';
import { describe, expect, it, vi } from 'vitest';

import { installFixtureFetchMock, jsonResponse } from '../../test/fetch-mock.js';
import Page from './+page.svelte';
import { baseline, saveToDevice } from './slotTestDevice.js';

const slotsUrl = '/api/autopush/slots';
const scenarios = ['frontend_core_routes', 'autopush_routes', 'v1_profile_routes'];

describe('editable Auto-Push slot catalog', () => {
    it.each([
        ['missing slot', (data) => data.slots.pop()],
        ['missing volume override', (data) => delete data.slots[0].volumeConfigured],
        ['wrong muted volume type', (data) => { data.slots[2].muteVolume = '2'; }],
        ['invalid persistence', (data) => { data.slots[0].alertPersist = 6; }],
        ['missing slot name', (data) => delete data.slots[0].name],
        ['string arrow policy', (data) => { data.slots[1].priorityArrowOnly = 'false'; }],
        ['missing profile', (data) => delete data.slots[2].profile],
        ['unknown default', (data) => { data.activeSlot = -1; }]
    ])('withholds writes for a %s', async (_, corrupt) => {
        const slots = baseline();
        corrupt(slots);
        const fetchMock = installFixtureFetchMock(scenarios, [
            { method: 'GET', match: slotsUrl, respond: jsonResponse(slots) }
        ]);
        render(Page);
        expect(await screen.findByRole('button', { name: 'Reload saved slots' })).toBeEnabled();
        expect(screen.queryByRole('button', { name: 'Edit' })).not.toBeInTheDocument();
        expect(fetchMock.mock.calls.filter(([, init]) => init?.method === 'POST')).toHaveLength(0);
    });

    it('preserves persistence when a name-only edit follows recovery from an incomplete read', async () => {
        const stored = baseline();
        stored.slots[0].alertPersist = 5;
        const incomplete = structuredClone(stored);
        delete incomplete.slots[0].alertPersist;
        const read = vi.fn().mockImplementationOnce(() => jsonResponse(incomplete))
            .mockImplementation(() => jsonResponse(stored));
        const save = vi.fn(({ init }) => {
            saveToDevice(stored, Object.fromEntries(init.body));
            return jsonResponse({ success: true });
        });
        installFixtureFetchMock(scenarios, [
            { method: 'GET', match: slotsUrl, respond: read },
            { method: 'POST', match: '/api/autopush/slot', respond: save }
        ]);
        render(Page);
        await fireEvent.click(await screen.findByRole('button', { name: 'Reload saved slots' }));
        const card = (await screen.findByRole('heading', { name: 'Default' })).closest('.surface-card');
        await fireEvent.click(within(card).getByRole('button', { name: 'Edit' }));
        await fireEvent.input(screen.getByLabelText('Slot name'), { target: { value: 'Driver' } });
        await fireEvent.click(screen.getByRole('button', { name: 'Save slot' }));
        await screen.findByText('Slot saved!');
        expect(stored.slots[0].name).toBe('DRIVER');
        expect(stored.slots[0].alertPersist).toBe(5);
        expect(save).toHaveBeenCalledOnce();
        for (const [request] of read.mock.calls) expect(request.init.cache).toBe('no-store');
    });

    it('keeps the last catalog and requires a reload when activation readback omits the slots', async () => {
        const stored = baseline();
        let activated = false;
        installFixtureFetchMock(scenarios, [
            { method: 'GET', match: slotsUrl, respond: () => jsonResponse(activated
                ? { ...stored, activeSlot: 0, slots: undefined } : stored) },
            { method: 'POST', match: '/api/autopush/activate', respond: () => {
                activated = true;
                return jsonResponse({ success: true });
            } }
        ]);
        render(Page);
        const card = (await screen.findByRole('heading', { name: 'Default' })).closest('.surface-card');
        await fireEvent.click(within(card).getByRole('button', { name: 'Set as default' }));
        await waitFor(() => expect(screen.getByRole('button', { name: 'Reload saved slots' })).toBeEnabled());
        expect(within(card).getByRole('button', { name: 'Edit' })).toBeDisabled();
        expect(screen.queryByText('Slot 1 set as default')).not.toBeInTheDocument();
    });
});
