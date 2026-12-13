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
    const slot = stored.slots[Number(fields.slot)];
    slot.profile = fields.profile;
    if ('name' in fields) slot.name = fields.name;
    if ('color' in fields) slot.color = Number(fields.color);
    if ('alertPersist' in fields) slot.alertPersist = Number(fields.alertPersist);
    if ('priorityArrowOnly' in fields) slot.priorityArrowOnly = fields.priorityArrowOnly === 'true';
    if ('volumeConfigured' in fields) {
        slot.volumeConfigured = fields.volumeConfigured === 'true';
        slot.volume = Number(fields.volume ?? 0);
        slot.muteVolume = Number(fields.muteVol ?? 0);
    }
    if ('darkModeConfigured' in fields) {
        slot.darkModeConfigured = fields.darkModeConfigured === 'true';
        slot.darkMode = fields.darkMode === 'true';
    }
}
