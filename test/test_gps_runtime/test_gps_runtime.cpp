#include <unity.h>

#include "../../src/modules/gps/gps_runtime_module.h"
#include "../../src/modules/gps/gps_runtime_module.cpp"  // Pull implementation for UNIT_TEST.

class ObdRuntimeModule {
  public:
    bool getFreshSpeed(uint32_t, float&, uint32_t&) const { return false; }
};

#include "../../src/modules/speed/speed_source_selector.cpp"
#include "../../src/modules/speed_mute/speed_mute_module.cpp"

#ifndef ARDUINO
SerialClass Serial;
#endif

unsigned long mockMillis = 0;
unsigned long mockMicros = 0;

namespace {
GpsRuntimeModule gpsRuntimeModule;
}

static void resetRuntime() {
    gpsRuntimeModule = GpsRuntimeModule();
    mockMillis = 1;
    mockMicros = 1000;
    gpsRuntimeModule.begin(true);
}

void setUp() {
    resetRuntime();
}

void tearDown() {
}

void test_valid_rmc_updates_speed_and_fix() {
    const bool accepted = gpsRuntimeModule.injectNmeaSentenceForTest(
        "$GPRMC,123519,A,4807.038,N,01131.000,E,010.0,084.4,230394,003.1,W*6F", 1000);
    TEST_ASSERT_TRUE(accepted);

    GpsRuntimeStatus status = gpsRuntimeModule.snapshot(1000);
    TEST_ASSERT_TRUE(status.sampleValid);
    TEST_ASSERT_TRUE(status.hasFix);
    TEST_ASSERT_EQUAL_UINT32(0, status.fixAgeMs);
    TEST_ASSERT_EQUAL_UINT32(1, status.hardwareSamples);
    TEST_ASSERT_FLOAT_WITHIN(0.02f, 11.50779f, status.speedMph);

    float speedMph = 0.0f;
    uint32_t tsMs = 0;
    TEST_ASSERT_TRUE(gpsRuntimeModule.getFreshSpeed(2500, speedMph, tsMs));
    TEST_ASSERT_FLOAT_WITHIN(0.02f, 11.50779f, speedMph);
    TEST_ASSERT_EQUAL_UINT32(1000, tsMs);
}

void test_valid_gga_sets_quality_without_speed_sample() {
    const bool accepted = gpsRuntimeModule.injectNmeaSentenceForTest(
        "$GPGGA,123520,4807.038,N,01131.000,E,1,08,0.9,545.4,M,46.9,M,,*4D", 2000);
    TEST_ASSERT_TRUE(accepted);

    GpsRuntimeStatus status = gpsRuntimeModule.snapshot(2000);
    TEST_ASSERT_TRUE(status.hasFix);
    TEST_ASSERT_FALSE(status.sampleValid);
    TEST_ASSERT_EQUAL_UINT8(8, status.satellites);
    TEST_ASSERT_FLOAT_WITHIN(0.001f, 0.9f, status.hdop);
    TEST_ASSERT_EQUAL_UINT32(0, status.fixAgeMs);

    for (uint32_t nowMs = 7000; nowMs <= 22000; nowMs += 5000) {
        TEST_ASSERT_TRUE(gpsRuntimeModule.injectNmeaSentenceForTest(
            "$GPGGA,123520,4807.038,N,01131.000,E,1,08,0.9,545.4,M,46.9,M,,*4D", nowMs));
        gpsRuntimeModule.update(nowMs);
        status = gpsRuntimeModule.snapshot(nowMs);
        TEST_ASSERT_TRUE(status.hasFix);
        TEST_ASSERT_FALSE(status.sampleValid);
        TEST_ASSERT_EQUAL_UINT32(0, status.fixAgeMs);
    }
    TEST_ASSERT_TRUE(gpsRuntimeModule.injectNmeaSentenceForTest(
        "$GPGGA,123520,4807.038,N,01131.000,E,0,08,0.9,545.4,M,46.9,M,,*4C", 23000));
    TEST_ASSERT_FALSE(gpsRuntimeModule.snapshot(23000).hasFix);
    TEST_ASSERT_EQUAL_UINT32(UINT32_MAX, gpsRuntimeModule.snapshot(23000).fixAgeMs);
}

void test_gga_rejects_signed_and_overflowing_unsigned_fields() {
    TEST_ASSERT_FALSE(gpsRuntimeModule.injectNmeaSentenceForTest(
        "$GPGGA,123520,4807.038,N,01131.000,E,-1,-1,0.9,545.4,M,46.9,M,,*74", 2100));
    TEST_ASSERT_FALSE(gpsRuntimeModule.injectNmeaSentenceForTest(
        "$GPGGA,123520,4807.038,N,01131.000,E,4294967296,08,0.9,545.4,M,46.9,M,,*72", 2200));
    TEST_ASSERT_FALSE(gpsRuntimeModule.injectNmeaSentenceForTest(
        "$GPGGA,123520,4807.038,N,01131.000,E,1,4294967296,0.9,545.4,M,46.9,M,,*4B", 2300));

    const GpsRuntimeStatus status = gpsRuntimeModule.snapshot(2300);
    TEST_ASSERT_FALSE(status.hasFix);
    TEST_ASSERT_EQUAL_UINT8(0, status.satellites);
    TEST_ASSERT_EQUAL_UINT32(3, status.parseFailures);
}

void test_bad_checksum_is_rejected_and_counted() {
    const bool accepted = gpsRuntimeModule.injectNmeaSentenceForTest(
        "$GPRMC,123519,A,4807.038,N,01131.000,E,010.0,084.4,230394,003.1,W*00", 3000);
    TEST_ASSERT_FALSE(accepted);

    GpsRuntimeStatus status = gpsRuntimeModule.snapshot(3000);
    TEST_ASSERT_EQUAL_UINT32(1, status.sentencesSeen);
    TEST_ASSERT_EQUAL_UINT32(1, status.checksumFailures);
    TEST_ASSERT_EQUAL_UINT32(1, status.parseFailures);
    TEST_ASSERT_FALSE(status.sampleValid);
}

void test_fix_loss_invalidates_speed_sample() {
    TEST_ASSERT_TRUE(gpsRuntimeModule.injectNmeaSentenceForTest(
        "$GPRMC,123519,A,4807.038,N,01131.000,E,010.0,084.4,230394,003.1,W*6F", 1000));
    TEST_ASSERT_TRUE(gpsRuntimeModule.injectNmeaSentenceForTest(
        "$GPRMC,123521,V,4807.038,N,01131.000,E,000.0,000.0,230394,003.1,W*7A", 2000));

    GpsRuntimeStatus status = gpsRuntimeModule.snapshot(2000);
    TEST_ASSERT_FALSE(status.sampleValid);
    TEST_ASSERT_FALSE(status.hasFix);
}

void test_invalid_rmc_releases_speed_mute_while_gga_retains_position() {
    TEST_ASSERT_TRUE(gpsRuntimeModule.injectNmeaSentenceForTest(
        "$GPGGA,123520,4807.038,N,01131.000,E,1,08,0.9,545.4,M,46.9,M,,*4D", 9900));
    TEST_ASSERT_TRUE(gpsRuntimeModule.injectNmeaSentenceForTest(
        "$GPRMC,123519,A,4807.038,N,01131.000,E,000.0,084.4,230394,003.1,W*6E", 10000));
    SpeedSourceSelector selector;
    selector.begin(nullptr, false, &gpsRuntimeModule, true);
    SpeedMuteModule mute;
    mute.begin(true, 25, 3, 0);
    selector.update(10000);
    auto selected = selector.selectedSpeed();
    TEST_ASSERT_TRUE(selected.valid);
    TEST_ASSERT_TRUE(mute.update(selected.speedMph, selected.valid, 10000).shouldMute);

    TEST_ASSERT_TRUE(gpsRuntimeModule.injectNmeaSentenceForTest(
        "$GPRMC,123521,V,4807.038,N,01131.000,E,000.0,000.0,230394,003.1,W*7A", 11000));
    gpsRuntimeModule.update(11000);
    selector.update(11000);
    selected = selector.selectedSpeed();
    TEST_ASSERT_TRUE(gpsRuntimeModule.snapshot(11000).hasFix);
    TEST_ASSERT_FALSE(gpsRuntimeModule.snapshot(11000).sampleValid);
    TEST_ASSERT_FALSE(selected.valid);
    TEST_ASSERT_FALSE(mute.update(selected.speedMph, selected.valid, 11000).shouldMute);

    TEST_ASSERT_TRUE(gpsRuntimeModule.injectNmeaSentenceForTest(
        "$GPRMC,123519,A,4807.038,N,01131.000,E,040.0,084.4,230394,003.1,W*6A", 12000));
    selector.update(12000);
    selected = selector.selectedSpeed();
    TEST_ASSERT_TRUE(selected.valid);
    TEST_ASSERT_EQUAL_UINT32(12000, selected.timestampMs);
    TEST_ASSERT_FLOAT_WITHIN(0.02f, 46.03116f, selected.speedMph);
    TEST_ASSERT_FALSE(mute.update(selected.speedMph, selected.valid, 12000).shouldMute);
}

void test_invalid_coordinate_is_rejected() {
    const bool accepted = gpsRuntimeModule.injectNmeaSentenceForTest(
        "$GPGGA,123520,4807.038,N,01161.000,E,1,08,0.9,545.4,M,46.9,M,,*48", 2500);
    TEST_ASSERT_FALSE(accepted);

    GpsRuntimeStatus status = gpsRuntimeModule.snapshot(2500);
    TEST_ASSERT_FALSE(status.hasFix);
    TEST_ASSERT_EQUAL_UINT32(1, status.parseFailures);
}

void test_rejected_gga_does_not_commit_quality_or_promote_gps() {
    TEST_ASSERT_TRUE(gpsRuntimeModule.injectNmeaSentenceForTest(
        "$GPGGA,123520,4807.038,N,01131.000,E,0,03,1.2,545.4,M,46.9,M,,*4D", 900));
    TEST_ASSERT_TRUE(gpsRuntimeModule.injectNmeaSentenceForTest(
        "$GPRMC,123519,A,4807.038,N,01131.000,E,010.0,084.4,230394,003.1,W*6F", 1000));

    ObdRuntimeModule obd;
    SpeedSourceSelector selector;
    selector.begin(&obd, false, &gpsRuntimeModule, true);
    selector.update(1000);
    TEST_ASSERT_EQUAL(SpeedSource::NONE, selector.selectedSpeed().source);

    TEST_ASSERT_FALSE(gpsRuntimeModule.injectNmeaSentenceForTest(
        "$GPGGA,123520,4807.038,N,01161.000,E,1,08,0.9,545.4,M,46.9,M,,*48", 1100));

    const GpsRuntimeStatus status = gpsRuntimeModule.snapshot(1100);
    TEST_ASSERT_EQUAL_UINT8(3, status.satellites);
    TEST_ASSERT_FLOAT_WITHIN(0.001f, 1.2f, status.hdop);
    selector.update(1100);
    TEST_ASSERT_EQUAL(SpeedSource::NONE, selector.selectedSpeed().source);
}

void test_detection_timeout_disables_runtime_polling() {
    gpsRuntimeModule.update(61010);

    GpsRuntimeStatus status = gpsRuntimeModule.snapshot(61010);
    TEST_ASSERT_TRUE(status.detectionTimedOut);
    TEST_ASSERT_FALSE(status.parserActive);
    TEST_ASSERT_FALSE(status.moduleDetected);
}

void test_stale_fix_is_cleared() {
    TEST_ASSERT_TRUE(gpsRuntimeModule.injectNmeaSentenceForTest(
        "$GPRMC,123519,A,4807.038,N,01131.000,E,010.0,084.4,230394,003.1,W*6F", 1000));

    gpsRuntimeModule.update(17002);
    GpsRuntimeStatus status = gpsRuntimeModule.snapshot(17002);
    TEST_ASSERT_FALSE(status.hasFix);
    TEST_ASSERT_FALSE(status.sampleValid);
    TEST_ASSERT_EQUAL_UINT32(UINT32_MAX, status.fixAgeMs);
}

static void checkNoFixGgaCannotKeepRmcFixAlive(uint32_t fixMs) {
    TEST_ASSERT_TRUE(gpsRuntimeModule.injectNmeaSentenceForTest(
        "$GPRMC,123519,A,4807.038,N,01131.000,E,010.0,084.4,230394,003.1,W*6F", fixMs));
    for (uint32_t ageMs = 1000; ageMs <= 15000; ageMs += 1000) {
        const uint32_t nowMs = fixMs + ageMs;
        TEST_ASSERT_TRUE(gpsRuntimeModule.injectNmeaSentenceForTest(
            "$GPGGA,123520,4807.038,N,01131.000,E,0,08,0.9,545.4,M,46.9,M,,*4C", nowMs));
        gpsRuntimeModule.update(nowMs);
        TEST_ASSERT_TRUE(gpsRuntimeModule.snapshot(nowMs).hasFix);
    }

    gpsRuntimeModule.update(fixMs + 15001);
    const GpsRuntimeStatus stale = gpsRuntimeModule.snapshot(fixMs + 15001);
    TEST_ASSERT_FALSE(stale.hasFix);
    TEST_ASSERT_FALSE(stale.sampleValid);
    TEST_ASSERT_EQUAL_UINT32(UINT32_MAX, stale.fixAgeMs);
    TEST_ASSERT_TRUE(stale.stableHasFix);

    // The existing display hold runs from the last sentence processed while
    // the RMC fix was still within its 15-second lifetime.
    for (uint32_t ageMs = 16000; ageMs <= 18000; ageMs += 1000) {
        const uint32_t nowMs = fixMs + ageMs;
        TEST_ASSERT_TRUE(gpsRuntimeModule.injectNmeaSentenceForTest(
            "$GPGGA,123520,4807.038,N,01131.000,E,0,08,0.9,545.4,M,46.9,M,,*4C", nowMs));
        gpsRuntimeModule.update(nowMs);
        TEST_ASSERT_FALSE(gpsRuntimeModule.snapshot(nowMs).hasFix);
        TEST_ASSERT_TRUE(gpsRuntimeModule.snapshot(nowMs).stableHasFix);
    }
    TEST_ASSERT_TRUE(gpsRuntimeModule.injectNmeaSentenceForTest(
        "$GPGGA,123520,4807.038,N,01131.000,E,0,08,0.9,545.4,M,46.9,M,,*4C", fixMs + 18001));
    gpsRuntimeModule.update(fixMs + 18001);
    TEST_ASSERT_FALSE(gpsRuntimeModule.snapshot(fixMs + 18001).stableHasFix);

    TEST_ASSERT_TRUE(gpsRuntimeModule.injectNmeaSentenceForTest(
        "$GPRMC,123519,A,4807.038,N,01131.000,E,010.0,084.4,230394,003.1,W*6F", fixMs + 19000));
    gpsRuntimeModule.update(fixMs + 19000);
    const GpsRuntimeStatus reacquired = gpsRuntimeModule.snapshot(fixMs + 19000);
    TEST_ASSERT_TRUE(reacquired.hasFix);
    TEST_ASSERT_TRUE(reacquired.stableHasFix);
    TEST_ASSERT_EQUAL_UINT32(0, reacquired.fixAgeMs);
    float speedMph = 0.0f;
    uint32_t sampleTsMs = 0;
    TEST_ASSERT_TRUE(gpsRuntimeModule.getFreshSpeed(fixMs + 19000, speedMph, sampleTsMs));
    TEST_ASSERT_EQUAL_UINT32(fixMs + 19000, sampleTsMs);
}

void test_no_fix_gga_cannot_keep_rmc_fix_alive() {
    checkNoFixGgaCannotKeepRmcFixAlive(1000);
}

void test_no_fix_gga_cannot_keep_rmc_fix_alive_across_rollover() {
    checkNoFixGgaCannotKeepRmcFixAlive(UINT32_MAX - 7000U);
}

void test_each_fix_source_keeps_its_own_age_after_the_other_withdraws() {
    const char* gga = "$GPGGA,123520,4807.038,N,01131.000,E,1,08,0.9,545.4,M,46.9,M,,*4D";
    const char* noGga = "$GPGGA,123520,4807.038,N,01131.000,E,0,08,0.9,545.4,M,46.9,M,,*4C";
    const char* rmc = "$GPRMC,123519,A,4807.038,N,01131.000,E,010.0,084.4,230394,003.1,W*6F";
    const char* noRmc = "$GPRMC,123521,V,4807.038,N,01131.000,E,000.0,000.0,230394,003.1,W*7A";
    for (bool ggaFirst : {false, true}) {
        for (uint32_t start : {0u, UINT32_MAX - 10000u}) {
            resetRuntime();
            auto send = [&](const char* sentence, uint32_t age) {
                TEST_ASSERT_TRUE(gpsRuntimeModule.injectNmeaSentenceForTest(sentence, start + age));
                gpsRuntimeModule.update(start + age);
            };
            const char* older = ggaFirst ? gga : rmc;
            const char* newer = ggaFirst ? rmc : gga;
            const char* withdrawal = ggaFirst ? noRmc : noGga;
            send(older, 0);
            send(newer, 4000);
            send(withdrawal, 5000);
            auto fallback = gpsRuntimeModule.snapshot(start + 5000);
            TEST_ASSERT_TRUE(fallback.hasFix);
            TEST_ASSERT_EQUAL_UINT32(5000, fallback.fixAgeMs);
            TEST_ASSERT_FALSE(fallback.sampleValid);

            // Only the newer source keeps reporting through the older one's expiration.
            for (uint32_t age = 6000; age <= 30000; age += 1000) send(newer, age);
            send(withdrawal, 31000);
            auto dropped = gpsRuntimeModule.snapshot(start + 31000);
            TEST_ASSERT_FALSE(dropped.hasFix);
            TEST_ASSERT_EQUAL_UINT32(UINT32_MAX, dropped.fixAgeMs);
            TEST_ASSERT_TRUE(dropped.stableHasFix);
            TEST_ASSERT_FALSE(dropped.sampleValid);
            send(withdrawal, 33001);
            TEST_ASSERT_FALSE(gpsRuntimeModule.snapshot(start + 33001).stableHasFix);
            send(older, 34000);
            TEST_ASSERT_TRUE(gpsRuntimeModule.snapshot(start + 34000).stableHasFix);
            TEST_ASSERT_EQUAL_UINT32(0, gpsRuntimeModule.snapshot(start + 34000).fixAgeMs);
            TEST_ASSERT_EQUAL(!ggaFirst, gpsRuntimeModule.snapshot(start + 34000).sampleValid);
        }
    }
}

void test_no_fix_gga_preserves_fresh_rmc_without_refreshing_speed() {
    TEST_ASSERT_TRUE(gpsRuntimeModule.injectNmeaSentenceForTest(
        "$GPRMC,123519,A,4807.038,N,01131.000,E,010.0,084.4,230394,003.1,W*6F", 1000));
    TEST_ASSERT_TRUE(gpsRuntimeModule.injectNmeaSentenceForTest(
        "$GPGGA,123520,4807.038,N,01131.000,E,0,08,0.9,545.4,M,46.9,M,,*4C", 4000));
    gpsRuntimeModule.update(4000);
    const GpsRuntimeStatus status = gpsRuntimeModule.snapshot(4000);
    TEST_ASSERT_TRUE(status.hasFix);
    TEST_ASSERT_TRUE(status.sampleValid);
    TEST_ASSERT_EQUAL_UINT32(3000, status.fixAgeMs);
    float speedMph = 0.0f;
    uint32_t sampleTsMs = 0;
    TEST_ASSERT_TRUE(gpsRuntimeModule.getFreshSpeed(4000, speedMph, sampleTsMs));
    TEST_ASSERT_FLOAT_WITHIN(0.02f, 11.50779f, speedMph);
    TEST_ASSERT_EQUAL_UINT32(1000, sampleTsMs);
    TEST_ASSERT_FALSE(gpsRuntimeModule.getFreshSpeed(4001, speedMph, sampleTsMs));
}

void test_valid_gga_refreshes_fix_without_refreshing_rmc_speed() {
    TEST_ASSERT_TRUE(gpsRuntimeModule.injectNmeaSentenceForTest(
        "$GPRMC,123519,A,4807.038,N,01131.000,E,010.0,084.4,230394,003.1,W*6F", 1000));
    TEST_ASSERT_TRUE(gpsRuntimeModule.injectNmeaSentenceForTest(
        "$GPGGA,123520,4807.038,N,01131.000,E,1,08,0.9,545.4,M,46.9,M,,*4D", 4000));
    gpsRuntimeModule.update(4000);
    TEST_ASSERT_EQUAL_UINT32(0, gpsRuntimeModule.snapshot(4000).fixAgeMs);
    float speedMph = 0.0f;
    uint32_t sampleTsMs = 0;
    TEST_ASSERT_TRUE(gpsRuntimeModule.getFreshSpeed(4000, speedMph, sampleTsMs));
    TEST_ASSERT_EQUAL_UINT32(1000, sampleTsMs);
    TEST_ASSERT_FALSE(gpsRuntimeModule.getFreshSpeed(4001, speedMph, sampleTsMs));
    gpsRuntimeModule.update(19000);
    TEST_ASSERT_TRUE(gpsRuntimeModule.snapshot(19000).hasFix);
    gpsRuntimeModule.update(19001);
    TEST_ASSERT_FALSE(gpsRuntimeModule.snapshot(19001).hasFix);
}

void test_exact_rollover_fix_is_fresh_and_ages_normally() {
    mockMillis = 0;
    TEST_ASSERT_TRUE(gpsRuntimeModule.injectNmeaSentenceForTest(
        "$GPRMC,123519,A,4807.038,N,01131.000,E,010.0,084.4,230394,003.1,W*6F", 0));

    const GpsRuntimeStatus atRollover = gpsRuntimeModule.snapshot(0);
    TEST_ASSERT_TRUE(atRollover.sampleValid);
    TEST_ASSERT_TRUE(atRollover.hasFix);
    TEST_ASSERT_TRUE(atRollover.stableHasFix);
    TEST_ASSERT_EQUAL_UINT32(0, atRollover.sampleAgeMs);
    TEST_ASSERT_EQUAL_UINT32(0, atRollover.fixAgeMs);
    TEST_ASSERT_EQUAL_UINT32(0, atRollover.stableFixAgeMs);
    TEST_ASSERT_EQUAL_UINT32(0, atRollover.lastSentenceAgeMs);
    TEST_ASSERT_TRUE(atRollover.firstFixRecorded);
    TEST_ASSERT_EQUAL_UINT32(0, atRollover.firstFixMs);

    float speedMph = 0.0f;
    uint32_t sampleTsMs = UINT32_MAX;
    TEST_ASSERT_TRUE(gpsRuntimeModule.getFreshSpeed(3000, speedMph, sampleTsMs));
    TEST_ASSERT_EQUAL_UINT32(0, sampleTsMs);
    TEST_ASSERT_FALSE(gpsRuntimeModule.getFreshSpeed(3001, speedMph, sampleTsMs));

    gpsRuntimeModule.update(15000);
    TEST_ASSERT_TRUE(gpsRuntimeModule.snapshot(15000).hasFix);
    gpsRuntimeModule.update(15001);
    const GpsRuntimeStatus stale = gpsRuntimeModule.snapshot(15001);
    TEST_ASSERT_FALSE(stale.hasFix);
    TEST_ASSERT_FALSE(stale.sampleValid);
    TEST_ASSERT_EQUAL_UINT32(UINT32_MAX, stale.fixAgeMs);
    TEST_ASSERT_TRUE(gpsRuntimeModule.injectNmeaSentenceForTest(
        "$GPRMC,123519,A,4807.038,N,01131.000,E,010.0,084.4,230394,003.1,W*6F", 16000));
    GpsRuntimeStatus laterFix = gpsRuntimeModule.snapshot(16000);
    TEST_ASSERT_TRUE(laterFix.firstFixRecorded);
    TEST_ASSERT_EQUAL_UINT32(0, laterFix.firstFixMs);

    gpsRuntimeModule.setEnabled(false);
    gpsRuntimeModule.setEnabled(true);
    TEST_ASSERT_TRUE(gpsRuntimeModule.injectNmeaSentenceForTest(
        "$GPRMC,123519,A,4807.038,N,01131.000,E,010.0,084.4,230394,003.1,W*6F", 17000));
    const GpsRuntimeStatus afterEnableCycle = gpsRuntimeModule.snapshot(17000);
    TEST_ASSERT_TRUE(afterEnableCycle.firstFixRecorded);
    TEST_ASSERT_EQUAL_UINT32(0, afterEnableCycle.firstFixMs);

    resetRuntime();
    mockMillis = 0;
    TEST_ASSERT_TRUE(gpsRuntimeModule.injectNmeaSentenceForTest(
        "$GPRMC,123519,A,4807.038,N,01131.000,E,010.0,084.4,230394,003.1,W*6F", 0));
    TEST_ASSERT_TRUE(gpsRuntimeModule.injectNmeaSentenceForTest(
        "$GPRMC,123521,V,4807.038,N,01131.000,E,000.0,000.0,230394,003.1,W*7A", 1));
    TEST_ASSERT_TRUE(gpsRuntimeModule.snapshot(3000).stableHasFix);
    TEST_ASSERT_FALSE(gpsRuntimeModule.snapshot(3001).stableHasFix);

    resetRuntime();
    mockMillis = 1;
    TEST_ASSERT_TRUE(gpsRuntimeModule.injectNmeaSentenceForTest(
        "$GPRMC,123519,A,4807.038,N,01131.000,E,010.0,084.4,230394,003.1,W*6F", 1));
    TEST_ASSERT_TRUE(gpsRuntimeModule.getFreshSpeed(2, speedMph, sampleTsMs));
    gpsRuntimeModule.update(15002);
    TEST_ASSERT_FALSE(gpsRuntimeModule.snapshot(15002).hasFix);
}

void test_stable_fix_holds_briefly_after_fix_drop() {
    gpsRuntimeModule.setScaffoldSample(32.0f, true, 8, 0.9f, 1000);
    mockMillis = 2000;
    gpsRuntimeModule.clearSample();

    GpsRuntimeStatus held = gpsRuntimeModule.snapshot(3500);
    TEST_ASSERT_FALSE(held.hasFix);
    TEST_ASSERT_TRUE(held.stableHasFix);
    TEST_ASSERT_EQUAL_UINT8(8, held.stableSatellites);

    GpsRuntimeStatus expired = gpsRuntimeModule.snapshot(5005);
    TEST_ASSERT_FALSE(expired.stableHasFix);
    TEST_ASSERT_EQUAL_UINT8(0, expired.stableSatellites);
}

void test_expired_stable_fix_stays_expired_across_full_clock_cycle() {
    gpsRuntimeModule.setScaffoldSample(25.0f, true, 7, 0.8f, 1000);
    gpsRuntimeModule.setScaffoldSample(0, false, 0, 99.0f, 1100);
    TEST_ASSERT_TRUE(gpsRuntimeModule.snapshot(2000).stableHasFix);
    gpsRuntimeModule.update(5000);
    TEST_ASSERT_FALSE(gpsRuntimeModule.snapshot(5000).stableHasFix);
    gpsRuntimeModule.update(UINT32_MAX);
    gpsRuntimeModule.update(1500);
    TEST_ASSERT_FALSE(gpsRuntimeModule.snapshot(1500).stableHasFix);
    gpsRuntimeModule.setScaffoldSample(25.0f, true, 7, 0.8f, 1600);
    TEST_ASSERT_TRUE(gpsRuntimeModule.snapshot(1600).stableHasFix);
}

void test_stable_satellites_slew_toward_raw_count() {
    gpsRuntimeModule.setScaffoldSample(25.0f, true, 6, 0.8f, 1000);
    GpsRuntimeStatus first = gpsRuntimeModule.snapshot(1000);
    TEST_ASSERT_EQUAL_UINT8(6, first.satellites);
    TEST_ASSERT_EQUAL_UINT8(6, first.stableSatellites);

    gpsRuntimeModule.setScaffoldSample(25.0f, true, 10, 0.8f, 2000);
    GpsRuntimeStatus second = gpsRuntimeModule.snapshot(2000);
    TEST_ASSERT_EQUAL_UINT8(10, second.satellites);
    TEST_ASSERT_EQUAL_UINT8(7, second.stableSatellites);

    gpsRuntimeModule.setScaffoldSample(25.0f, true, 10, 0.8f, 3000);
    GpsRuntimeStatus third = gpsRuntimeModule.snapshot(3000);
    TEST_ASSERT_EQUAL_UINT8(8, third.stableSatellites);
}

void test_repeated_rmc_refreshes_retained_speed_sample() {
    const bool first = gpsRuntimeModule.injectNmeaSentenceForTest(
        "$GPRMC,123519,A,4807.038,N,01131.000,E,010.0,084.4,150226,003.1,W*62", 1000);
    TEST_ASSERT_TRUE(first);

    const bool second = gpsRuntimeModule.injectNmeaSentenceForTest(
        "$GPRMC,123529,A,4807.038,N,01131.000,E,010.0,084.4,150226,003.1,W*61", 11000);
    TEST_ASSERT_TRUE(second);

    const GpsRuntimeStatus status = gpsRuntimeModule.snapshot(11000);
    TEST_ASSERT_EQUAL_UINT32(2, status.hardwareSamples);
    TEST_ASSERT_EQUAL_UINT32(11000, status.sampleTsMs);
    float speedMph = 0.0f;
    uint32_t sampleTsMs = 0;
    TEST_ASSERT_TRUE(gpsRuntimeModule.getFreshSpeed(12000, speedMph, sampleTsMs));
    TEST_ASSERT_FLOAT_WITHIN(0.02f, 11.50779f, speedMph);
    TEST_ASSERT_EQUAL_UINT32(11000, sampleTsMs);
}

void test_new_gps_speed_can_be_selected_in_the_same_loop() {
    TEST_ASSERT_TRUE(gpsRuntimeModule.injectNmeaSentenceForTest(
        "$GPGGA,123520,4807.038,N,01131.000,E,1,08,0.9,545.4,M,46.9,M,,*4D", 1000));
    TEST_ASSERT_TRUE(gpsRuntimeModule.injectNmeaSentenceForTest(
        "$GPRMC,123519,A,4807.038,N,01131.000,E,010.0,084.4,230394,003.1,W*6F", 1000));

    ObdRuntimeModule obd;
    SpeedSourceSelector selector;
    selector.begin(&obd, false, &gpsRuntimeModule, true);
    selector.update(1000);

    const SpeedSelection selected = selector.selectedSpeed();
    TEST_ASSERT_TRUE(selected.valid);
    TEST_ASSERT_EQUAL(SpeedSource::GPS, selected.source);
    TEST_ASSERT_FLOAT_WITHIN(0.02f, 11.50779f, selected.speedMph);
    TEST_ASSERT_EQUAL_UINT32(1000, selected.timestampMs);
}

void test_missing_rmc_speed_preserves_fix_without_authorizing_speed_mute() {
    TEST_ASSERT_TRUE(gpsRuntimeModule.injectNmeaSentenceForTest(
        "$GPGGA,123520,4807.038,N,01131.000,E,1,08,0.9,545.4,M,46.9,M,,*4D", 9900));
    TEST_ASSERT_TRUE(gpsRuntimeModule.injectNmeaSentenceForTest(
        "$GPRMC,123519,A,4807.038,N,01131.000,E,,084.4,230394,003.1,W*40", 10000));

    SpeedSourceSelector selector;
    selector.begin(nullptr, false, &gpsRuntimeModule, true);
    selector.update(10000);
    const SpeedSelection selected = selector.selectedSpeed();
    TEST_ASSERT_FALSE(selected.valid);
    TEST_ASSERT_EQUAL(SpeedSource::NONE, selected.source);
    const auto status = gpsRuntimeModule.snapshot(10000);
    TEST_ASSERT_TRUE(status.hasFix);
    TEST_ASSERT_FALSE(status.sampleValid);
    TEST_ASSERT_EQUAL_UINT32(0, status.hardwareSamples);

    SpeedMuteModule mute;
    mute.begin(true, 25, 3, 0);
    TEST_ASSERT_FALSE(mute.update(selected.speedMph, selected.valid, 10000).shouldMute);
}

void test_missing_rmc_speed_releases_measured_zero_mute_and_allows_reacquisition() {
    TEST_ASSERT_TRUE(gpsRuntimeModule.injectNmeaSentenceForTest(
        "$GPGGA,123520,4807.038,N,01131.000,E,1,08,0.9,545.4,M,46.9,M,,*4D", 9900));
    TEST_ASSERT_TRUE(gpsRuntimeModule.injectNmeaSentenceForTest(
        "$GPRMC,123519,A,4807.038,N,01131.000,E,000.0,084.4,230394,003.1,W*6E", 10000));
    SpeedSourceSelector selector;
    selector.begin(nullptr, false, &gpsRuntimeModule, true);
    selector.update(10000);
    SpeedMuteModule mute;
    mute.begin(true, 25, 3, 0);
    auto selected = selector.selectedSpeed();
    TEST_ASSERT_TRUE(selected.valid);
    TEST_ASSERT_FLOAT_WITHIN(0.001f, 0.0f, selected.speedMph);
    TEST_ASSERT_TRUE(mute.update(selected.speedMph, selected.valid, 10000).shouldMute);

    TEST_ASSERT_TRUE(gpsRuntimeModule.injectNmeaSentenceForTest(
        "$GPRMC,123519,A,4807.038,N,01131.000,E,,084.4,230394,003.1,W*40", 10100));
    selector.update(10100);
    selected = selector.selectedSpeed();
    TEST_ASSERT_FALSE(selected.valid);
    TEST_ASSERT_FALSE(mute.update(selected.speedMph, selected.valid, 10100).shouldMute);
    TEST_ASSERT_EQUAL_UINT32(1, gpsRuntimeModule.snapshot(10100).hardwareSamples);

    TEST_ASSERT_TRUE(gpsRuntimeModule.injectNmeaSentenceForTest(
        "$GPRMC,123519,A,4807.038,N,01131.000,E,040.0,084.4,230394,003.1,W*6A", 10200));
    selector.update(10200);
    selected = selector.selectedSpeed();
    TEST_ASSERT_TRUE(selected.valid);
    TEST_ASSERT_FLOAT_WITHIN(0.02f, 46.03116f, selected.speedMph);
    TEST_ASSERT_FALSE(mute.update(selected.speedMph, selected.valid, 10200).shouldMute);
}

void test_overlong_sentence_is_rejected() {
    char longSentence[160];
    for (size_t i = 0; i < sizeof(longSentence) - 1; ++i) {
        longSentence[i] = 'A';
    }
    longSentence[sizeof(longSentence) - 1] = '\0';

    TEST_ASSERT_FALSE(gpsRuntimeModule.injectNmeaSentenceForTest(longSentence, 4000));
    GpsRuntimeStatus status = gpsRuntimeModule.snapshot(4000);
    TEST_ASSERT_EQUAL_UINT32(1, status.bufferOverruns);
}

static void injectGoodQuality(uint32_t nowMs) {
    TEST_ASSERT_TRUE(gpsRuntimeModule.injectNmeaSentenceForTest(
        "$GPGGA,123520,4807.038,N,01131.000,E,1,08,0.9,545.4,M,46.9,M,,*4D", nowMs));
}

static void injectStoppedSpeed(uint32_t nowMs) {
    TEST_ASSERT_TRUE(gpsRuntimeModule.injectNmeaSentenceForTest(
        "$GPRMC,123519,A,4807.038,N,01131.000,E,000.0,084.4,230394,003.1,W*6E", nowMs));
}

static void assertMalformedRmcCannotMute(const char* sentence) {
    resetRuntime();
    injectGoodQuality(9900);
    const bool accepted = gpsRuntimeModule.injectNmeaSentenceForTest(sentence, 10000);
    SpeedSourceSelector selector;
    selector.begin(nullptr, false, &gpsRuntimeModule, true);
    selector.update(10000);
    const auto selected = selector.selectedSpeed();
    SpeedMuteModule mute;
    mute.begin(true, 25, 3, 0);
    TEST_ASSERT_FALSE_MESSAGE(mute.update(selected.speedMph, selected.valid, 10000).shouldMute, sentence);
    TEST_ASSERT_FALSE(selected.valid);
    TEST_ASSERT_FALSE(accepted);
    const auto status = gpsRuntimeModule.snapshot(10000);
    TEST_ASSERT_EQUAL_UINT32(0, status.checksumFailures);
    TEST_ASSERT_EQUAL_UINT32(0, status.hardwareSamples);
    TEST_ASSERT_TRUE(status.qualityFresh);
}

void test_repeated_rmc_status_cannot_authorize_speed_mute() {
    // Inserting a pair of identical characters leaves the XOR checksum intact.
    assertMalformedRmcCannotMute("$GPRMC,123519,AAA,4807.038,N,01131.000,E,000.0,084.4,230394,003.1,W*6E");
}

void test_repeated_hemisphere_cannot_authorize_speed_mute() {
    assertMalformedRmcCannotMute("$GPRMC,123519,A,4807.038,NNN,01131.000,E,000.0,084.4,230394,003.1,W*6E");
}

void test_invalid_speed_cannot_become_a_stop_or_refresh_an_old_stop() {
    injectGoodQuality(9900);
    injectStoppedSpeed(10000);
    TEST_ASSERT_FALSE(gpsRuntimeModule.injectNmeaSentenceForTest(
        "$GPRMC,123519,A,4807.038,N,01131.000,E,300.0,084.4,230394,003.1,W*6D", 10100));
    TEST_ASSERT_FALSE(gpsRuntimeModule.snapshot(10100).sampleValid);
    TEST_ASSERT_EQUAL_UINT32(1, gpsRuntimeModule.snapshot(10100).hardwareSamples);
    for (float speed : {-1.0f, 251.0f}) {
        gpsRuntimeModule.setScaffoldSample(speed, true, 8, 0.9f, 10200);
        TEST_ASSERT_FALSE(gpsRuntimeModule.snapshot(10200).sampleValid);
    }
    gpsRuntimeModule.setScaffoldSample(0, false, 0, 99.0f, 10300);
    injectGoodQuality(10400);
    TEST_ASSERT_FALSE(gpsRuntimeModule.snapshot(10400).sampleValid);
    gpsRuntimeModule.setScaffoldSample(250, true, 8, 0.9f, 10500);
    TEST_ASSERT_TRUE(gpsRuntimeModule.snapshot(10500).sampleValid);
}

void test_truncated_coordinates_cannot_authorize_speed_mute() {
    // Losing both '1' digits in longitude leaves the checksum unchanged.
    assertMalformedRmcCannotMute("$GPRMC,123519,A,4807.038,N,031.000,E,000.0,084.4,230394,003.1,W*6E");
    TEST_ASSERT_FALSE(gpsRuntimeModule.injectNmeaSentenceForTest(
        "$GPGGA,123520,4807.038,N,031.000,E,1,08,0.9,545.4,M,46.9,M,,*4D", 10100));
    TEST_ASSERT_EQUAL_UINT32(200, gpsRuntimeModule.snapshot(10100).qualityAgeMs);
}

void test_non_decimal_nmea_fields_cannot_authorize_speed_mute() {
    assertMalformedRmcCannotMute("$GPRMC,123519,A,4807.038,N,01131.000,E,1e-99,084.4,230394,003.1,W*39");
    assertMalformedRmcCannotMute("$GPRMC,123519,A,4807.038,N,01131.000,E,0x0,084.4,230394,003.1,W*38");
    assertMalformedRmcCannotMute("$GPRMC,123519,A,0x0,N,01131.000,E,000.0,084.4,230394,003.1,W*08");
    TEST_ASSERT_FALSE(gpsRuntimeModule.injectNmeaSentenceForTest(
        "$GPGGA,123520,4807.038,N,01131.000,E,1,08,9e-1,545.4,M,46.9,M,,*2A", 10100));
    TEST_ASSERT_EQUAL_UINT32(200, gpsRuntimeModule.snapshot(10100).qualityAgeMs);
    TEST_ASSERT_TRUE(gpsRuntimeModule.injectNmeaSentenceForTest(
        "$GNRMC,123519.00,a,4807.038,n,01131.000,e,0,084.4,230394,,,A*76", 10200));
    TEST_ASSERT_TRUE(gpsRuntimeModule.snapshot(10200).sampleValid);
}

void test_fresh_rmc_does_not_keep_old_gga_quality_eligible_for_speed_mute() {
    injectGoodQuality(1000);
    SpeedSourceSelector selector;
    selector.begin(nullptr, false, &gpsRuntimeModule, true);
    SpeedMuteModule mute;
    mute.begin(true, 25, 3, 0);
    for (uint32_t nowMs = 1000; nowMs <= 62000; nowMs += 1000) {
        injectStoppedSpeed(nowMs);
        gpsRuntimeModule.update(nowMs);
        selector.update(nowMs);
        const auto selected = selector.selectedSpeed();
        const bool qualityFresh = nowMs - 1000 <= GpsRuntimeModule::QUALITY_MAX_AGE_MS;
        TEST_ASSERT_EQUAL(qualityFresh, selected.valid);
        TEST_ASSERT_EQUAL(qualityFresh && nowMs >= 1500,
                          mute.update(selected.speedMph, selected.valid, nowMs).shouldMute);
        const auto status = gpsRuntimeModule.snapshot(nowMs);
        TEST_ASSERT_TRUE(status.hasFix);
        TEST_ASSERT_TRUE(status.stableHasFix);
        TEST_ASSERT_EQUAL_UINT32(0, status.sampleAgeMs);
        TEST_ASSERT_EQUAL_UINT32(nowMs - 1000, status.qualityAgeMs);
        TEST_ASSERT_EQUAL(qualityFresh, status.qualityFresh);
        TEST_ASSERT_EQUAL_UINT8(qualityFresh ? 8 : 0, status.stableSatellites);
        float speed = -1;
        uint32_t timestamp = 0;
        TEST_ASSERT_TRUE(gpsRuntimeModule.getFreshSpeed(nowMs, speed, timestamp));
        TEST_ASSERT_EQUAL_UINT32(nowMs, timestamp);
    }
    injectGoodQuality(63000);
    injectStoppedSpeed(63000);
    selector.update(63000);
    const auto selected = selector.selectedSpeed();
    TEST_ASSERT_TRUE(selected.valid);
    TEST_ASSERT_TRUE(mute.update(selected.speedMph, selected.valid, 63000).shouldMute);
}

void test_quality_expiry_handles_zero_rollover_and_exact_boundary() {
    for (uint32_t qualityTime : {uint32_t{0}, UINT32_MAX - 1000u}) {
        resetRuntime();
        injectGoodQuality(qualityTime);
        SpeedSourceSelector selector;
        selector.begin(nullptr, false, &gpsRuntimeModule, true);
        const uint32_t boundary = qualityTime + GpsRuntimeModule::QUALITY_MAX_AGE_MS;
        injectStoppedSpeed(boundary);
        selector.update(boundary);
        TEST_ASSERT_TRUE(selector.selectedSpeed().valid);
        TEST_ASSERT_TRUE(gpsRuntimeModule.snapshot(boundary).qualityFresh);
        injectStoppedSpeed(boundary + 1u);
        selector.update(boundary + 1u);
        TEST_ASSERT_FALSE(selector.selectedSpeed().valid);
        TEST_ASSERT_FALSE(gpsRuntimeModule.snapshot(boundary + 1u).qualityFresh);
        TEST_ASSERT_EQUAL_UINT32(GpsRuntimeModule::QUALITY_MAX_AGE_MS + 1u,
                                gpsRuntimeModule.snapshot(boundary + 1u).qualityAgeMs);
    }
}

void test_invalid_gga_cannot_refresh_quality_and_no_fix_gga_cannot_authorize_mute() {
    injectGoodQuality(1000);
    for (uint32_t nowMs = 2000; nowMs <= 10000; nowMs += 1000) {
        TEST_ASSERT_FALSE(gpsRuntimeModule.injectNmeaSentenceForTest(
            "$GPGGA,123520,4807.038,N,01131.000,E,1,08,0.9,545.4,M,46.9,M,,*00", nowMs));
        injectStoppedSpeed(nowMs);
    }
    SpeedSourceSelector selector;
    selector.begin(nullptr, false, &gpsRuntimeModule, true);
    selector.update(10000);
    TEST_ASSERT_TRUE(selector.snapshotAt(10000).gpsFresh);
    TEST_ASSERT_FALSE(selector.selectedSpeed().valid);
    TEST_ASSERT_EQUAL_UINT32(9000, gpsRuntimeModule.snapshot(10000).qualityAgeMs);

    TEST_ASSERT_TRUE(gpsRuntimeModule.injectNmeaSentenceForTest(
        "$GPGGA,123520,4807.038,N,01131.000,E,0,08,0.9,545.4,M,46.9,M,,*4C", 10000));
    selector.update(10000);
    TEST_ASSERT_TRUE(gpsRuntimeModule.snapshot(10000).hasFix); // Current RMC position remains valid.
    TEST_ASSERT_FALSE(selector.selectedSpeed().valid);
    injectGoodQuality(10100);
    selector.update(10100);
    TEST_ASSERT_TRUE(selector.selectedSpeed().valid);
}

void test_expired_quality_cannot_reappear_after_a_full_millis_cycle() {
    injectGoodQuality(1000);
    injectStoppedSpeed(5000);
    gpsRuntimeModule.update(5000); // The real loop observes and latches expiry.
    TEST_ASSERT_FALSE(gpsRuntimeModule.snapshot(5000).qualityFresh);
    // After a complete counter cycle only the RMC stream is still arriving.
    injectStoppedSpeed(1000);
    gpsRuntimeModule.update(1000);
    SpeedSourceSelector selector;
    selector.begin(nullptr, false, &gpsRuntimeModule, true);
    selector.update(1000);
    TEST_ASSERT_TRUE(selector.snapshotAt(1000).gpsFresh);
    TEST_ASSERT_FALSE(selector.selectedSpeed().valid);
    injectGoodQuality(1000);
    selector.update(1000);
    TEST_ASSERT_TRUE(selector.selectedSpeed().valid);
}

void test_expired_speed_cannot_reappear_while_gga_keeps_fix_and_quality() {
    for (const uint32_t start : {0u, 1000u, UINT32_MAX - 2000u}) {
        gpsRuntimeModule.setEnabled(false);
        gpsRuntimeModule.setEnabled(true);
        injectGoodQuality(start);
        injectStoppedSpeed(start);
        SpeedSourceSelector selector;
        selector.begin(nullptr, false, &gpsRuntimeModule, true);
        const uint32_t boundary = start + GpsRuntimeModule::SAMPLE_MAX_AGE_MS;
        injectGoodQuality(boundary);
        gpsRuntimeModule.update(boundary);
        selector.update(boundary);
        TEST_ASSERT_TRUE(selector.selectedSpeed().valid);
        injectGoodQuality(boundary + 1u);
        gpsRuntimeModule.update(boundary + 1u);
        selector.update(boundary + 1u);
        TEST_ASSERT_FALSE(selector.selectedSpeed().valid);
        TEST_ASSERT_FALSE(gpsRuntimeModule.snapshot(boundary + 1u).sampleValid);
        TEST_ASSERT_TRUE(gpsRuntimeModule.snapshot(boundary + 1u).hasFix);

        // After observed expiry, alias the original timestamp through a full
        // counter cycle. Only fresh position/quality arrives, not new speed.
        injectGoodQuality(start);
        gpsRuntimeModule.update(start);
        selector.update(start);
        TEST_ASSERT_TRUE(gpsRuntimeModule.snapshot(start).qualityFresh);
        TEST_ASSERT_FALSE(selector.selectedSpeed().valid);
        injectStoppedSpeed(start);
        gpsRuntimeModule.update(start);
        selector.update(start);
        TEST_ASSERT_TRUE(selector.selectedSpeed().valid);
    }
}

int main() {
    UNITY_BEGIN();
    RUN_TEST(test_valid_rmc_updates_speed_and_fix);
    RUN_TEST(test_valid_gga_sets_quality_without_speed_sample);
    RUN_TEST(test_gga_rejects_signed_and_overflowing_unsigned_fields);
    RUN_TEST(test_bad_checksum_is_rejected_and_counted);
    RUN_TEST(test_fix_loss_invalidates_speed_sample);
    RUN_TEST(test_invalid_rmc_releases_speed_mute_while_gga_retains_position);
    RUN_TEST(test_invalid_coordinate_is_rejected);
    RUN_TEST(test_rejected_gga_does_not_commit_quality_or_promote_gps);
    RUN_TEST(test_detection_timeout_disables_runtime_polling);
    RUN_TEST(test_stale_fix_is_cleared);
    RUN_TEST(test_no_fix_gga_cannot_keep_rmc_fix_alive);
    RUN_TEST(test_each_fix_source_keeps_its_own_age_after_the_other_withdraws);
    RUN_TEST(test_no_fix_gga_cannot_keep_rmc_fix_alive_across_rollover);
    RUN_TEST(test_no_fix_gga_preserves_fresh_rmc_without_refreshing_speed);
    RUN_TEST(test_valid_gga_refreshes_fix_without_refreshing_rmc_speed);
    RUN_TEST(test_exact_rollover_fix_is_fresh_and_ages_normally);
    RUN_TEST(test_stable_fix_holds_briefly_after_fix_drop);
    RUN_TEST(test_expired_stable_fix_stays_expired_across_full_clock_cycle);
    RUN_TEST(test_stable_satellites_slew_toward_raw_count);
    RUN_TEST(test_overlong_sentence_is_rejected);
    RUN_TEST(test_repeated_rmc_refreshes_retained_speed_sample);
    RUN_TEST(test_new_gps_speed_can_be_selected_in_the_same_loop);
    RUN_TEST(test_missing_rmc_speed_preserves_fix_without_authorizing_speed_mute);
    RUN_TEST(test_missing_rmc_speed_releases_measured_zero_mute_and_allows_reacquisition);
    RUN_TEST(test_repeated_rmc_status_cannot_authorize_speed_mute);
    RUN_TEST(test_repeated_hemisphere_cannot_authorize_speed_mute);
    RUN_TEST(test_invalid_speed_cannot_become_a_stop_or_refresh_an_old_stop);
    RUN_TEST(test_truncated_coordinates_cannot_authorize_speed_mute);
    RUN_TEST(test_non_decimal_nmea_fields_cannot_authorize_speed_mute);
    RUN_TEST(test_fresh_rmc_does_not_keep_old_gga_quality_eligible_for_speed_mute);
    RUN_TEST(test_quality_expiry_handles_zero_rollover_and_exact_boundary);
    RUN_TEST(test_invalid_gga_cannot_refresh_quality_and_no_fix_gga_cannot_authorize_mute);
    RUN_TEST(test_expired_quality_cannot_reappear_after_a_full_millis_cycle);
    RUN_TEST(test_expired_speed_cannot_reappear_while_gga_keeps_fix_and_quality);
    return UNITY_END();
}
