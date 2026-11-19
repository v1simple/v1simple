#include <unity.h>
#include "../mocks/Arduino.h"
#include "boot_metadata.h"

SerialClass Serial;
unsigned long mockMillis = 0, mockMicros = 0;

void setUp() {
    mock_preferences::reset();
    mock_nvs::reset();
}
void tearDown() {}

void test_absent_boot_metadata_starts_at_one_without_claiming_a_previous_outcome() {
    TEST_ASSERT_EQUAL(BootMetadata::BootRequest::Normal, BootMetadata::consumeMaintenanceRequest());
    TEST_ASSERT_EQUAL_UINT32(1, BootMetadata::reserveBootId());
    TEST_ASSERT_EQUAL(ShutdownEvidence::Unknown, BootMetadata::previousShutdown(1));
    TEST_ASSERT_EQUAL_UINT32(2, BootMetadata::reserveBootId());
}

void test_failed_read_can_neither_consume_the_request_nor_replace_an_existing_counter() {
    Preferences prefs;
    TEST_ASSERT_TRUE(prefs.begin("v1boot", false));
    TEST_ASSERT_EQUAL_UINT(1, prefs.putBool(kNvsMaintenanceBootReq, true));
    TEST_ASSERT_EQUAL_UINT(4, prefs.putUInt(kNvsBootId, 700));
    mock_nvs::set_nth_read_result("v1boot", kNvsMaintenanceBootReq, -1, mock_nvs::ReadStage::Scalar, 1);
    TEST_ASSERT_EQUAL(BootMetadata::BootRequest::Unavailable, BootMetadata::consumeMaintenanceRequest());
    TEST_ASSERT_TRUE(prefs.getBool(kNvsMaintenanceBootReq));
    TEST_ASSERT_EQUAL(BootMetadata::BootRequest::Maintenance, BootMetadata::consumeMaintenanceRequest());
    TEST_ASSERT_EQUAL(BootMetadata::BootRequest::Normal, BootMetadata::consumeMaintenanceRequest());

    mock_nvs::set_nth_read_result("v1boot", kNvsBootId, -1, mock_nvs::ReadStage::Scalar, 1);
    TEST_ASSERT_EQUAL_UINT32(0, BootMetadata::reserveBootId());
    TEST_ASSERT_EQUAL_UINT32(700, prefs.getUInt(kNvsBootId));
    TEST_ASSERT_EQUAL_UINT32(701, BootMetadata::reserveBootId());
    TEST_ASSERT_EQUAL_UINT32(702, BootMetadata::reserveBootId());
    prefs.putUInt(kNvsBootId, UINT32_MAX);
    TEST_ASSERT_EQUAL_UINT32(0, BootMetadata::reserveBootId());
    TEST_ASSERT_EQUAL_UINT32(UINT32_MAX, prefs.getUInt(kNvsBootId));
}

void test_failed_maintenance_clear_preserves_the_request_for_later_boot_selection() {
    Preferences prefs;
    prefs.begin("v1boot", false);
    prefs.putBool(kNvsMaintenanceBootReq, true);
    mock_preferences::set_fail_writes_for_key(kNvsMaintenanceBootReq);
    TEST_ASSERT_EQUAL(BootMetadata::BootRequest::Unavailable, BootMetadata::consumeMaintenanceRequest());
    TEST_ASSERT_TRUE(prefs.getBool(kNvsMaintenanceBootReq));
    mock_preferences::set_fail_writes_for_key(nullptr);
    TEST_ASSERT_EQUAL(BootMetadata::BootRequest::Maintenance, BootMetadata::consumeMaintenanceRequest());
}

void test_failed_marker_clear_followed_by_power_loss_cannot_reuse_an_older_clean_boot() {
    const uint32_t clean = BootMetadata::reserveBootId();
    TEST_ASSERT_TRUE(BootMetadata::writeShutdownEvidence(clean, true));
    const uint32_t interrupted = BootMetadata::reserveBootId();
    TEST_ASSERT_EQUAL(ShutdownEvidence::Clean, BootMetadata::previousShutdown(interrupted));
    mock_preferences::set_fail_writes(true);
    TEST_ASSERT_FALSE(BootMetadata::writeShutdownEvidence(interrupted, false));
    mock_preferences::set_fail_writes(false);
    const uint32_t following = BootMetadata::reserveBootId();
    TEST_ASSERT_EQUAL(ShutdownEvidence::Unclean, BootMetadata::previousShutdown(following));
    mock_nvs::set_nth_read_result("v1boot", kNvsLastCleanBoot, -1, mock_nvs::ReadStage::Scalar, 1);
    TEST_ASSERT_EQUAL(ShutdownEvidence::Unknown, BootMetadata::previousShutdown(following));
    TEST_ASSERT_FALSE(BootMetadata::writeShutdownEvidence(0, true));
}

void test_an_unscoped_legacy_clean_bit_is_not_a_shutdown_receipt() {
    Preferences prefs;
    prefs.begin("v1boot", false);
    prefs.putUInt(kNvsBootId, 700);
    prefs.putBool(kNvsCleanShutdn, true);
    TEST_ASSERT_EQUAL(ShutdownEvidence::Unknown, BootMetadata::previousShutdown(BootMetadata::reserveBootId()));
    TEST_ASSERT_FALSE(prefs.getBool(kNvsCleanShutdn));
}

void test_aborted_same_boot_marker_cannot_claim_clean_when_its_revoke_write_fails() {
    for (bool retry : {false, true}) {
        setUp();
        const auto id = BootMetadata::reserveBootId();
        TEST_ASSERT_TRUE(BootMetadata::writeShutdownEvidence(id, true));
        mock_preferences::set_fail_writes_for_key(kNvsLastCleanBoot);
        TEST_ASSERT_TRUE(BootMetadata::writeShutdownEvidence(id, false));
        mock_preferences::set_fail_writes_for_key(nullptr);
        if (retry) TEST_ASSERT_TRUE(BootMetadata::writeShutdownEvidence(id, true));
        TEST_ASSERT_EQUAL(retry ? ShutdownEvidence::Clean : ShutdownEvidence::Unclean,
                          BootMetadata::previousShutdown(BootMetadata::reserveBootId()));
    }
}

void test_unidentified_intervening_boot_breaks_the_chain_of_clean_receipts() {
    const auto earlier = BootMetadata::reserveBootId();
    TEST_ASSERT_TRUE(BootMetadata::writeShutdownEvidence(earlier, true));
    mock_nvs::set_read_result("v1boot", kNvsBootId, -1, mock_nvs::ReadStage::Scalar);
    TEST_ASSERT_EQUAL_UINT32(0, BootMetadata::reserveBootId());
    mock_preferences::set_fail_writes_for_key(kNvsLastCleanBoot);
    TEST_ASSERT_TRUE(BootMetadata::recordUnidentifiedBoot());
    mock_nvs::set_read_result("v1boot", kNvsBootId, ESP_OK, mock_nvs::ReadStage::Scalar);
    mock_preferences::set_fail_writes_for_key(nullptr);
    const auto recovered = BootMetadata::reserveBootId();
    TEST_ASSERT_EQUAL_UINT32(earlier + 1, recovered);
    TEST_ASSERT_EQUAL(ShutdownEvidence::Unknown, BootMetadata::previousShutdown(recovered));
    TEST_ASSERT_TRUE(BootMetadata::writeShutdownEvidence(recovered, true));
    TEST_ASSERT_EQUAL(ShutdownEvidence::Clean, BootMetadata::previousShutdown(BootMetadata::reserveBootId()));
}

int main() {
    UNITY_BEGIN();
    RUN_TEST(test_unidentified_intervening_boot_breaks_the_chain_of_clean_receipts);
    RUN_TEST(test_aborted_same_boot_marker_cannot_claim_clean_when_its_revoke_write_fails);
    RUN_TEST(test_absent_boot_metadata_starts_at_one_without_claiming_a_previous_outcome);
    RUN_TEST(test_failed_read_can_neither_consume_the_request_nor_replace_an_existing_counter);
    RUN_TEST(test_failed_maintenance_clear_preserves_the_request_for_later_boot_selection);
    RUN_TEST(test_failed_marker_clear_followed_by_power_loss_cannot_reuse_an_older_clean_boot);
    RUN_TEST(test_an_unscoped_legacy_clean_bit_is_not_a_shutdown_receipt);
    return UNITY_END();
}
