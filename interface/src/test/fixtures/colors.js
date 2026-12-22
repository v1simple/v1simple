import fixtures from './wifi-api.json';

// Use the captured response without legacy aliases or user customizations.
export function cloneDefaultColors() {
    const { body } = fixtures.scenarios.display_colors_success['GET /api/display/settings'][0];
    const colors = { ...body, brightness: 200, showBatteryPercent: false, muted: 0x4a49, persisted: 0x4208 };
    delete colors.wifiIcon;
    for (let i = 1; i <= 8; ++i) delete colors['barS' + i];
    return colors;
}
