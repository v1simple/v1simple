import fixtures from '../../test/fixtures/wifi-api.json';

export function baseline() {
    const slots = structuredClone(fixtures.scenarios.autopush_routes['GET /api/autopush/slots'][0].body);
    slots.schemaVersion = 4;
    slots.slots.forEach((slot, i) => Object.assign(slot, {
        color: [0x400a, 0x07e0, 0x8410][i],
        volumeConfigured: false, volume: 0, muteVolume: 0, darkModeConfigured: false, darkMode: false
    }));
    return slots;
}

export function saveToDevice(stored, fields) {
    Object.assign(stored.slots[Number(fields.slot)], {
        name: fields.name, color: Number(fields.color), profile: fields.profile,
        alertPersist: Number(fields.alertPersist), priorityArrowOnly: fields.priorityArrowOnly === 'true',
        volumeConfigured: fields.volumeConfigured === 'true',
        volume: Number(fields.volume ?? 0), muteVolume: Number(fields.muteVol ?? 0),
        darkModeConfigured: fields.darkModeConfigured === 'true', darkMode: fields.darkMode === 'true'
    });
}
