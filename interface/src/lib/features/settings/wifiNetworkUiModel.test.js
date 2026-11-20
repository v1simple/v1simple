import { describe, expect, it } from 'vitest';

import {
    applyWifiScanResponse,
    beginWifiScan,
    buildWifiEditorRequest,
    closeWifiEditorState,
    closeWifiScan,
    createWifiEditorState,
    createWifiScanState,
    disposeWifiScan,
    isCurrentWifiScan,
    openWifiEditorState,
    selectWifiScanNetwork,
    setWifiScanSaving
} from './wifiNetworkUiModel.js';

describe('WiFi network UI model', () => {
    it('invalidates an overlapping scan and ignores its stale response', () => {
        const first = beginWifiScan(createWifiScanState(), 1);
        const second = beginWifiScan(first, 2);

        expect(second.runId).toBe(first.runId + 1);
        expect(isCurrentWifiScan(second, first.runId)).toBe(false);
        expect(applyWifiScanResponse(second, first.runId, { networks: [{ ssid: 'Old' }] })).toEqual({
            state: second,
            accepted: false,
            shouldPoll: false
        });
    });

    it('invalidates responses when closed or disposed', () => {
        const active = beginWifiScan(createWifiScanState());
        const closed = closeWifiScan(active);
        const disposed = disposeWifiScan(active);

        expect(closed.closed).toBe(true);
        expect(isCurrentWifiScan(closed.state, active.runId)).toBe(false);
        expect(isCurrentWifiScan(disposed, active.runId)).toBe(false);
    });

    it('retains scanning state until a successful completed response refreshes results', () => {
        const active = beginWifiScan(createWifiScanState());
        const pending = applyWifiScanResponse(active, active.runId, {
            scanning: true,
            networks: [{ ssid: 'TooEarly' }]
        });
        const completed = applyWifiScanResponse(pending.state, active.runId, {
            scanning: false,
            networks: [{ ssid: 'Fresh', secure: true }]
        });

        expect(pending).toMatchObject({ accepted: true, shouldPoll: true });
        expect(pending.state.networks).toEqual([]);
        expect(completed).toMatchObject({ accepted: true, shouldPoll: false });
        expect(completed.state.networks).toEqual([{ ssid: 'Fresh', secure: true }]);
    });

    it('resets scan selection and refuses a non-forced close while saving', () => {
        const active = beginWifiScan(createWifiScanState());
        const selected = selectWifiScanNetwork(active, { ssid: 'Garage', secure: true });
        const saving = setWifiScanSaving({ ...selected, password: 'secret' }, true);

        expect(closeWifiScan(saving)).toEqual({ state: saving, closed: false });
        expect(closeWifiScan(saving, { force: true }).state).toEqual({
            ...createWifiScanState(),
            runId: saving.runId + 1
        });
    });

    it('omits untouched priority and preserves the exact SSID on a label-only edit', () => {
        const editor = openWifiEditorState(
            3,
            {
                mode: 'edit',
                label: 'Garage',
                ssid: ' Hotspot ',
                hasExistingPassword: true
            }
        );

        editor.label = ' Phone ';
        expect(buildWifiEditorRequest(editor, ' Hotspot ')).toEqual({
            index: 3,
            expectedSsid: ' Hotspot ',
            label: 'Phone',
            expectedLabel: 'Garage',
            ssid: ' Hotspot '
        });
        expect(buildWifiEditorRequest({ ...editor, priority: 999 }).priority).toBe(255);
        expect(
            closeWifiEditorState(editor, { actionInFlight: true })
        ).toEqual({ state: editor, closed: false });
        expect(closeWifiEditorState(editor, { force: true })).toEqual({
            state: createWifiEditorState(),
            closed: true
        });
    });

    it('preserves whitespace-only SSIDs and rejects only an empty SSID', () => {
        const editor = openWifiEditorState(null, { ssid: '   ' });
        expect(buildWifiEditorRequest(editor).ssid).toBe('   ');
        expect(buildWifiEditorRequest({ ...editor, ssid: '' })).toBeNull();
    });

    it('guards explicit label changes with the exact value from the device', () => {
        const editor = openWifiEditorState(0, { mode: 'edit', ssid: 'Home', label: '  ' });
        expect(buildWifiEditorRequest(editor, 'Home')).toEqual({ index: 0, ssid: 'Home', expectedSsid: 'Home' });
        editor.label = '';
        expect(buildWifiEditorRequest(editor, 'Home')).toEqual({
            index: 0, ssid: 'Home', expectedSsid: 'Home', label: '', expectedLabel: '  '
        });
    });

    it('rejects null characters and labels longer than 32 encoded bytes', () => {
        const editor = openWifiEditorState(null, { ssid: 'Home' });
        for (const label of ['bad\0label', 'é'.repeat(16) + 'a']) {
            expect(buildWifiEditorRequest({ ...editor, label })).toBeNull();
        }
        const label = 'é'.repeat(16);
        expect(buildWifiEditorRequest({ ...editor, label: ' ' + label }).label).toBe(label);
    });
});
