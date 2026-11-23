import wifiApiFixtures from './wifi-api.json';

export function savedProfileBody(fields) {
    const { editRevision } = wifiApiFixtures.scenarios.v1_profile_routes['GET /api/v1/profile'][0].body;
    return { editRevision, ...fields };
}
