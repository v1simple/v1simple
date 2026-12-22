import wifiApiFixtures from './wifi-api.json';

export function savedProfileBody(fields) {
    const { editRevision } = wifiApiFixtures.scenarios.v1_profile_routes['GET /api/v1/profile'][0].body;
    return { editRevision, ...fields };
}

export function emptyOperationComponents(overrides = {}) {
    const empty = {
        requested: false, sent: false, verified: false,
        outcome: 'not_requested', reason: 'none'
    };
    return Object.fromEntries(
        ['userSettings', 'display', 'mode', 'volume', 'customFrequencies', 'factoryReset']
            .map((name) => [name, { ...empty, ...(overrides[name] || {}) }])
    );
}
