import { createRawSnippet } from 'svelte';
import { fireEvent, render, screen, waitFor, within } from '@testing-library/svelte';
import { afterEach, beforeEach, expect, it, vi } from 'vitest';
import { installFixtureFetchMock, jsonResponse } from '../../test/fetch-mock.js';
import fixtures from '../../test/fixtures/wifi-api.json';
import Layout from '../+layout.svelte';
import Devices from '../devices/+page.svelte';
import Profiles from './+page.svelte';

vi.mock('$app/state', async () => {
    const { SvelteURL } = await import('svelte/reactivity');
    return { page: { url: new SvelteURL('http://localhost/') } };
});

beforeEach(() => {
    vi.stubGlobal('confirm', () => true);
    vi.stubGlobal('matchMedia', () => ({ matches: false, addEventListener() {}, removeEventListener() {} }));
    sessionStorage.clear();
    localStorage.clear();
});
afterEach(() => vi.unstubAllGlobals());

const address = 'AA:BB:CC:DD:EE:FF';
const name = 'Daily Drive';
const profileRoutes = fixtures.scenarios.v1_profile_routes;
const stored = profileRoutes['GET /api/v1/profile'][0].body;
const revision = '0123456789abcde0';

function openCatalog(page, path, extra = []) {
    const reply = Promise.withResolvers();
    const write = vi.fn(() => reply.promise);
    const reboot = vi.fn(() => jsonResponse({ success: true }));
    installFixtureFetchMock(page === Devices ? ['frontend_core_routes', 'v1_device_routes', 'autopush_routes'] :
        ['frontend_core_routes', 'v1_profile_routes'], [
        { method: 'GET', match: '/api/status', respond: jsonResponse({ maintenanceBoot: true, wifi: {} }) },
        { method: 'POST', match: path, respond: write },
        { method: 'POST', match: '/api/system/reboot-normal', respond: reboot },
        ...extra
    ]);
    render(Layout, { children: createRawSnippet(() => ({ render: () => '<div></div>' })) });
    render(page);
    return { write, reboot, reply };
}

async function exitWhilePending(operation) {
    expect(operation.write).toHaveBeenCalledOnce();
    await fireEvent.click(await screen.findByRole('button', { name: 'Exit maintenance' }));
    expect(operation.reboot).not.toHaveBeenCalled();
}

async function checkExit(reboot, allowed) {
    if (allowed) await waitFor(() => expect(reboot).toHaveBeenCalledOnce());
    else {
        await screen.findByRole('button', { name: 'Exit maintenance' });
        expect(reboot).not.toHaveBeenCalled();
    }
}

it.each([
    ['rename button', 'name', 200], ['rename Enter', 'name', 200], ['rename Enter', 'name', 202],
    ['default slot', 'profile', 200], ['default slot', 'profile', 500],
    ['delete device', 'delete', 200], ['delete device', 'delete', 202]
])('waits for saved device %s (%s, HTTP %i)', async (action, suffix, status) => {
    const op = openCatalog(Devices, '/api/v1/devices/' + suffix);
    try {
        await screen.findByText('Daily Driver');
        if (suffix === 'name') {
            await fireEvent.click(screen.getByRole('button', { name: 'Rename' }));
            const input = screen.getByDisplayValue('Daily Driver');
            await fireEvent.input(input, { target: { value: 'Weekend' } });
            if (action === 'rename Enter') await fireEvent.keyDown(input, { key: 'Enter' });
            else await fireEvent.click(screen.getByRole('button', { name: 'Save' }));
        } else if (suffix === 'profile') {
            await fireEvent.change(screen.getByRole('combobox'), { target: { value: '3' } });
        } else {
            await fireEvent.click(screen.getByRole('button', { name: 'Delete' }));
        }
        expect(op.write.mock.calls[0][0].init.body.get('address')).toBe(address);
        await exitWhilePending(op);
        const result = suffix === 'delete' ? { operationPending: true } : { mirrorSyncPending: true };
        op.reply.resolve(jsonResponse({ success: status < 300, ...(status === 202 ? result : {}) }, status));
        await checkExit(op.reboot, status === 200);
    } finally {
        op.reply.resolve(jsonResponse({ success: false }, 500));
    }
});

function openProfiles(action) {
    const catalog = { schemaVersion: 4, profiles: [{ name }] };
    const path = action === 'delete' ? '/api/v1/profile/delete' : '/api/v1/profile';
    return openCatalog(Profiles, path, [
        { method: 'GET', match: '/api/v1/profiles', respond: jsonResponse(catalog) },
        { method: 'GET', match: '/api/v1/profile?', respond: jsonResponse({ ...stored, schemaVersion: 4, name }) }
    ]);
}

async function submitProfile(action, op) {
    const row = within((await screen.findByText(name, { selector: '.font-medium' })).closest('.surface-panel'));
    if (action === 'delete') await fireEvent.click(row.getByRole('button', { name: 'Delete' }));
    else if (action === 'edit') {
        await fireEvent.click(row.getByRole('button', { name: 'Edit' }));
        await fireEvent.input(await screen.findByLabelText('Description'), { target: { value: 'Weekend' } });
        await fireEvent.click(screen.getByRole('button', { name: 'Save Profile' }));
    } else {
        await fireEvent.click(screen.getByRole('button', { name: 'New Profile' }));
        await fireEvent.click(screen.getByRole('button', { name: 'Save as Profile' }));
        const dialog = within(screen.getByRole('dialog', { name: 'Save Profile' }));
        await fireEvent.input(dialog.getByLabelText('Profile Name'), { target: { value: 'Weekend' } });
        await fireEvent.click(dialog.getByRole('button', { name: 'Save' }));
        await fireEvent.click(dialog.getByRole('button', { name: 'Cancel' }));
    }
    expect(JSON.parse(op.write.mock.calls[0][0].init.body).name).toBe(action === 'create' ? 'Weekend' : name);
}

it.each([
    ['edit', 'confirmed'], ['edit', 'lost'], ['create', 'confirmed'], ['create', 'malformed'],
    ['delete', 'confirmed'], ['delete', 'lost'], ['delete', 'malformed']
])('waits for profile %s with a %s result', async (action, result) => {
    const op = openProfiles(action);
    try {
        await submitProfile(action, op);
        await exitWhilePending(op);
        if (result === 'lost') op.reply.reject(new TypeError('connection closed'));
        else op.reply.resolve(jsonResponse(result === 'confirmed' ? { success: true, editRevision: revision } : {}));
        await checkExit(op.reboot, result === 'confirmed');
    } finally {
        op.reply.resolve(jsonResponse({ success: false }, 500));
    }
});

it.each(['create', 'delete'])('does not report profile %s as saved from HTTP success headers alone', async (action) => {
    const op = openProfiles(action);
    await submitProfile(action, op);
    op.reply.resolve(jsonResponse({}));
    await screen.findByText(action === 'create' ? /could not confirm the new profile/i : 'Failed to delete');
    expect(screen.getByText(name, { selector: '.font-medium' })).toBeInTheDocument();
    expect(screen.queryByText('Weekend', { selector: '.font-medium' })).not.toBeInTheDocument();
    expect(op.write).toHaveBeenCalledOnce();
});

it.each(['apply', 'capture'])('leaves the target-bound %s operation in charge of its own reboot', async (action) => {
    const op = openCatalog(Profiles, '/api/v1/' + action, [
        { method: 'GET', match: '/api/v1/profiles', respond: jsonResponse({ schemaVersion: 4, profiles: [{ name }] }) },
        { method: 'GET', match: '/api/v1/profile?', respond: jsonResponse({ ...stored, schemaVersion: 4, name }) }
    ]);
    try {
        if (action === 'apply') {
            const row = within((await screen.findByText(name, { selector: '.font-medium' })).closest('.surface-panel'));
            await fireEvent.click(row.getByRole('button', { name: 'Edit' }));
            await fireEvent.click(await screen.findByRole('button', { name: 'Apply saved profile to V1' }));
            expect(op.write.mock.calls[0][0].init.body.get('profile')).toBe(name);
        } else {
            await fireEvent.click(await screen.findByRole('button', { name: 'Read fresh from V1' }));
        }
        expect(op.write.mock.calls[0][0].init.body.get('address')).toBe(address);
        await exitWhilePending(op);
        await screen.findByText(/device operation is in progress/i);
        op.reply.resolve(jsonResponse({ success: true, queued: true, rebooting: true, operationId: 42,
            state: 'pending_normal_boot', target: 'normal' }, 202));
        await screen.findByText(action === 'apply' ? /queued as operation 42/ : /restarting to read/);
        expect(op.reboot).not.toHaveBeenCalled();
    } finally {
        op.reply.resolve(jsonResponse({ success: false }, 503));
    }
});
