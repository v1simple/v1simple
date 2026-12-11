import fixtures from '../../test/fixtures/wifi-api.json';

export function baseline() {
    const slots = structuredClone(fixtures.scenarios.autopush_routes['GET /api/autopush/slots'][0].body);
    slots.schemaVersion = 4;
    slots.slots[0].color = 0x400a;
    return slots;
}

export function saveToDevice(stored, fields) {
    Object.assign(stored.slots[Number(fields.slot)], {
        name: fields.name, color: Number(fields.color), profile: fields.profile,
        alertPersist: Number(fields.alertPersist), priorityArrowOnly: fields.priorityArrowOnly === 'true',
        volumeConfigured: fields.volumeConfigured === 'true',
        volume: Number(fields.volume ?? 5), muteVolume: Number(fields.muteVol ?? 0),
        darkModeConfigured: fields.darkModeConfigured === 'true', darkMode: fields.darkMode === 'true'
    });
}
