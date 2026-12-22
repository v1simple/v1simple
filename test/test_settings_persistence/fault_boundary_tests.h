// Missing host durability boundaries. These hooks retain completed mock writes;
// they do not model hardware sync, flash erase, or controller buffering.
namespace persistence_faults {

void assertCompleteSettings(const V1Settings& expected, const V1Settings& actual) {
    assertSettingsEqual(expected, actual);
    TEST_ASSERT_EQUAL_UINT8(expected.autoPushProfileSchemaVersion, actual.autoPushProfileSchemaVersion);
#define ASSERT_MODIFIER(field) TEST_ASSERT_EQUAL_MESSAGE(expected.field, actual.field, #field)
    ASSERT_MODIFIER(slot0VolumeOverride);
    ASSERT_MODIFIER(slot1VolumeOverride);
    ASSERT_MODIFIER(slot2VolumeOverride);
    ASSERT_MODIFIER(slot0DarkModeOverride);
    ASSERT_MODIFIER(slot1DarkModeOverride);
    ASSERT_MODIFIER(slot2DarkModeOverride);
#undef ASSERT_MODIFIER
}

struct Fixture {
    fs::FS sd{g_tempRoot / "fault_sd"};
    fs::FS little{g_tempRoot / "fault_little"};
    StorageManager stores;
    V1ProfileManager catalog;
    SettingsManager manager{stores, catalog};
    V1Settings old;
    V1Profile road{"Road"};

    Fixture() {
        stores.setFilesystem(&sd, true);
        stores.setLittleFS(&little);
        TEST_ASSERT_TRUE(catalog.begin(stores));
        prepareCurrentBackupSource(manager.mutableSettings());
        road.description = "original profile";
        road.settings.bytes[0] = 17;
        TEST_ASSERT_TRUE(catalog.saveProfile(road).success);
        TEST_ASSERT_TRUE(manager.setWifiStaSlotCredentials(0, "OldNet", "old-password", "Old", 0));
        manager.mutableSettings().brightness = 33;
        manager.mutableSettings().slot0_default.profileName = "Road";
        TEST_ASSERT_TRUE(manager.saveDeferredBackup());
        old = manager.get();
    }

    JsonDocument incoming() {
        JsonDocument doc = credentialRestore("NewNet", "new-password");
        doc["brightness"] = 88;
        doc["autoPushProfileSchemaVersion"] = V1_PROFILE_SCHEMA_VERSION;
        doc["wifiStaSlots"][0]["label"] = "New";
        doc["wifiStaSlots"][0]["priority"] = 0;
        JsonObject profile = doc["profiles"].to<JsonArray>().add<JsonObject>();
        profile["name"] = "Road";
        profile["description"] = "replacement profile";
        profile["schemaVersion"] = V1_PROFILE_SCHEMA_VERSION;
        appendV1DetectorConfiguration(profile["detector"].to<JsonObject>(), road.detector);
        appendV1InTheBoxSettings(profile["inTheBox"].to<JsonObject>(), road.inTheBox);
        JsonArray bytes = profile["bytes"].to<JsonArray>();
        for (unsigned i = 0; i < 6; ++i) bytes.add(i == 0 ? 71 : road.settings.bytes[i]);
        return doc;
    }

    // Reopen both filesystems and all runtime owners over retained stores.
    // Compare the whole settings payload, raw NVS password, sidecar and the
    // profile independently; a cache or success return cannot satisfy this.
    void readBack(bool changed, bool retry = false) {
        resetDeferredSettingsBackupStateForTest();
        fs::FS reopenedSd{g_tempRoot / "fault_sd"};
        fs::FS reopenedLittle{g_tempRoot / "fault_little"};
        StorageManager restarted;
        restarted.setFilesystem(&reopenedSd, true);
        restarted.setLittleFS(&reopenedLittle);
        V1ProfileManager restartedCatalog;
        TEST_ASSERT_TRUE(restartedCatalog.begin(restarted));
        SettingsManager boot{restarted, restartedCatalog};
        boot.load();
        TEST_ASSERT_TRUE(boot.resolveStorageTransactionsForMutation());
        V1Settings expected = old;
        if (changed) {
            expected.brightness = 88;
            expected.wifiStaSlots[0].ssid = "NewNet";
            expected.wifiStaSlots[0].label = "New";
            expected.wifiStaSlots[0].priority = 0;
            expected.wifiStaSlots[0].lastConnectedAtSec = 0;
            expected.wifiClientSSID = "NewNet";
        }
        assertCompleteSettings(expected, boot.get());
        const char* password = changed ? "new-password" : "old-password";
        TEST_ASSERT_EQUAL_STRING(password, decodeObfuscatedFromStorage(
            mock_preferences::getString(WIFI_CLIENT_NS, kNvsWifiStaSlotPassword[0])).c_str());
        TEST_ASSERT_EQUAL_STRING(password, boot.getWifiStaSlotPassword(0).c_str());
        TEST_ASSERT_EQUAL_STRING(password, decodeObfuscatedFromStorage(loadWifiClientSecretFromSD(
            restarted, changed ? "NewNet" : "OldNet", 0)).c_str());
        for (fs::FS* medium : {&reopenedSd, &reopenedLittle}) {
            JsonDocument payload;
            TEST_ASSERT_TRUE(loadJsonFile(*medium, "/v1profiles/Road.json", payload));
            TEST_ASSERT_EQUAL_STRING(changed ? "replacement profile" : "original profile",
                                     payload["description"].as<const char*>());
            TEST_ASSERT_EQUAL_STRING("Road", payload["name"].as<const char*>());
            TEST_ASSERT_EQUAL_UINT(V1_PROFILE_SCHEMA_VERSION, payload["schemaVersion"].as<unsigned>());
            TEST_ASSERT_EQUAL_UINT(6, payload["bytes"].size());
            for (unsigned i = 0; i < 6; ++i)
                TEST_ASSERT_EQUAL_UINT8(changed && i == 0 ? 71 : road.settings.bytes[i], payload["bytes"][i].as<uint8_t>());
            V1DetectorConfiguration detector;
            TEST_ASSERT_TRUE(parseV1DetectorConfiguration(payload["detector"], detector));
            TEST_ASSERT_TRUE(detector == road.detector);
            V1InTheBoxSettings inTheBox;
            TEST_ASSERT_TRUE(parseV1InTheBoxSettings(payload["inTheBox"], inTheBox));
            TEST_ASSERT_TRUE(v1InTheBoxSettingsEqual(road.inTheBox, inTheBox));
            TEST_ASSERT_FALSE(medium->exists(RESTORE_TRANSACTION_PATH));
        }
        V1Profile profile;
        TEST_ASSERT_TRUE(restartedCatalog.loadProfile("Road", profile));
        for (unsigned i = 0; i < 6; ++i)
            TEST_ASSERT_EQUAL_UINT8(changed && i == 0 ? 71 : road.settings.bytes[i], profile.settings.bytes[i]);
        TEST_ASSERT_TRUE(profile.detector == road.detector);
        TEST_ASSERT_TRUE(v1InTheBoxSettingsEqual(road.inTheBox, profile.inTheBox));
        if (retry) {
            TEST_ASSERT_TRUE(boot.applyBackupDocument(incoming(), true).success);
        }
    }
};

void clearFaults() {
    mock_preferences::afterMutation() = {};
    mock_preferences::afterWrite() = {};
    mock_preferences::failClearNamespace().clear();
    mock_preferences::set_fail_writes_for_key(nullptr);
    fs::mock_reset_fs_open_state();
    fs::mock_reset_fs_remove_state();
}

void journalFileBoundary(bool secondary, const char* path, const char* operation) {
    Fixture fixture;
    const std::string target = (secondary ? fixture.little : fixture.sd).mockResolve(path).string();
    const bool failure = std::strcmp(operation, "fail") == 0;
    bool reached = false, reset = false, acknowledged = false;
    size_t failedCalls = 0;
    if (failure) mock_fs_detail::g_fail_write_full_path = target;
    else mock_fs_detail::g_after_file_operation = [&](const char* event, const std::string& fullPath) {
        if (fullPath == target && std::strcmp(event, operation) == 0) {
            reached = true;
            throw fs::SimulatedReset{};
        }
    };
    {
        SimulatedResetHeapScope heap;
        try { acknowledged = fixture.manager.applyBackupDocument(fixture.incoming(), true).success; }
        catch (const fs::SimulatedReset&) { reset = true; }
        failedCalls = mock_fs_detail::g_failed_write_calls;
        clearFaults();
        if (reset) heap.reclaimAfterReset();
    }
    if (failure) TEST_ASSERT_GREATER_THAN_UINT(0, failedCalls);
    TEST_ASSERT_FALSE(acknowledged);
    if (!failure) { TEST_ASSERT_TRUE(reached); TEST_ASSERT_TRUE(reset); }
    // Before Pending, partial witness/mirror bytes cannot authorize mutation.
    fixture.readBack(false, true);
    fixture.readBack(true);
}

void journalOwnerBoundary(unsigned occurrence, bool failCommit = false) {
    Fixture fixture;
    unsigned observed = 0;
    bool reset = false, acknowledged = false;
    if (failCommit) mock_preferences::set_fail_writes_for_key(kNvsCommittedGeneration);
    mock_preferences::afterMutation() = [&](const char* event, const char*, const char* key) {
        if (std::strcmp(event, "blob") == 0 && std::strcmp(key, restoreJournalLocation.ownerKey) == 0 &&
            ++observed == occurrence) throw fs::SimulatedReset{};
    };
    {
        SimulatedResetHeapScope heap;
        try { acknowledged = fixture.manager.applyBackupDocument(fixture.incoming(), true).success; }
        catch (const fs::SimulatedReset&) { reset = true; }
        clearFaults();
        if (reset) heap.reclaimAfterReset();
    }
    TEST_ASSERT_TRUE(reset);
    TEST_ASSERT_EQUAL_UINT(occurrence, observed);
    TEST_ASSERT_FALSE(acknowledged);
    fixture.readBack(false, true);
    fixture.readBack(true);
}

void restoreCommitOrCleanup(bool cleanup, bool failCleanup) {
    Fixture fixture;
    bool reset = false, acknowledged = false;
    bool journalRemovalFailed = false;
    if (failCleanup) {
        mock_fs_detail::g_after_file_operation = [&](const char* event, const std::string& fullPath) {
            if (std::strcmp(event, "remove_failed") == 0 && fullPath == fixture.sd.mockResolve(RESTORE_TRANSACTION_PATH))
                journalRemovalFailed = true;
        };
        mock_preferences::afterWrite() = [&](const char* key) {
            if (std::strcmp(key, kNvsCommittedGeneration) == 0)
                fs::mock_fail_next_remove_for_full_path(fixture.sd.mockResolve(RESTORE_TRANSACTION_PATH).c_str());
        };
    } else if (cleanup) {
        fs::mock_reset_after_remove(RESTORE_TRANSACTION_PATH);
    } else {
        mock_preferences::afterWrite() = [&](const char* key) {
            if (std::strcmp(key, kNvsCommittedGeneration) == 0) throw fs::SimulatedReset{};
        };
    }
    {
        SimulatedResetHeapScope heap;
        try { acknowledged = fixture.manager.applyBackupDocument(fixture.incoming(), true).success; }
        catch (const fs::SimulatedReset&) { reset = true; }
        clearFaults();
        if (reset) heap.reclaimAfterReset();
    }
    if (failCleanup)
        TEST_ASSERT_TRUE_MESSAGE(journalRemovalFailed, "Expected the SD restore journal removal to fail during apply");
    TEST_ASSERT_EQUAL(failCleanup, acknowledged); // Cleanup may follow durable commit.
    TEST_ASSERT_EQUAL(!failCleanup, reset);
    fixture.readBack(true);
    fixture.readBack(true); // Settled journals cannot undo the committed state.
}

void settingsEraseBoundary(const char* key, bool failClear) {
    Fixture fixture;
    TEST_ASSERT_TRUE(fixture.manager.saveDeferredBackup()); // Reuse an old A/B copy.
    const String staging = stagingNamespaceFor(activeNamespaceOrEmpty());
    bool reset = false, acknowledged = false;
    if (failClear) {
        // Refuse reuse, then also refuse the retry's namespace clear.
        mock_preferences::set_fail_writes_for_key(kNvsValid);
        mock_preferences::failClearNamespace() = staging.c_str();
    } else {
        if (std::strcmp(key, "clear") == 0) {
            mock_preferences::set_fail_writes_for_key(kNvsValid); // Take the clear retry.
        }
        mock_preferences::afterMutation() = [&](const char* event, const char* ns, const char* removed) {
            if (staging == ns && ((std::strcmp(key, "clear") == 0 && std::strcmp(event, "clear") == 0) ||
                (std::strcmp(event, "remove") == 0 && std::strcmp(key, removed) == 0)))
                throw fs::SimulatedReset{};
        };
    }
    try { acknowledged = fixture.manager.saveLocalSliderAdjustments(88, std::nullopt, false); }
    catch (const fs::SimulatedReset&) { reset = true; }
    const size_t failedClears = mock_preferences::failedClearCalls();
    clearFaults();
    TEST_ASSERT_FALSE(acknowledged);
    if (failClear) TEST_ASSERT_GREATER_THAN_UINT(0, failedClears);
    TEST_ASSERT_EQUAL(!failClear, reset);
    fixture.readBack(false, true);
    fixture.readBack(true);
}

void forgetEraseBoundary(bool afterCommit) {
    Fixture fixture;
    TEST_ASSERT_TRUE(fixture.manager.setWifiStaSlotCredentials(1, "SecondNet", "second-password", "Second", 1));
    fixture.old = fixture.manager.get();
    bool reset = false, acknowledged = false;
    mock_preferences::afterMutation() = [&](const char* event, const char* ns, const char* key) {
        if (std::strcmp(event, "remove") == 0 && std::strcmp(ns, WIFI_CLIENT_NS) == 0 &&
            std::strcmp(key, afterCommit ? kNvsWifiTxnReady : kNvsWifiStaSlotPassword[0]) == 0)
            throw fs::SimulatedReset{};
    };
    try { acknowledged = fixture.manager.clearWifiClientCredentials(); }
    catch (const fs::SimulatedReset&) { reset = true; }
    clearFaults();
    TEST_ASSERT_TRUE(reset);
    TEST_ASSERT_FALSE(acknowledged);
    for (unsigned i = 0; i < 2; ++i) {
        StorageManager restarted;
        restarted.setFilesystem(&fixture.sd, true);
        restarted.setLittleFS(&fixture.little);
        V1ProfileManager catalog;
        TEST_ASSERT_TRUE(catalog.begin(restarted));
        SettingsManager boot{restarted, catalog};
        boot.load();
        TEST_ASSERT_TRUE(boot.resolveStorageTransactionsForMutation());
        V1Settings expected = fixture.old;
        if (afterCommit) {
            expected.wifiClientEnabled = false;
            expected.wifiClientSSID = "";
            for (auto& slot : expected.wifiStaSlots) slot = WifiStaSlot{};
        }
        assertCompleteSettings(expected, boot.get());
        for (size_t slot = 0; slot < 2; ++slot) {
            TEST_ASSERT_EQUAL(!afterCommit, mock_preferences::namespaceHasKey(WIFI_CLIENT_NS, kNvsWifiStaSlotPassword[slot]));
            if (!afterCommit) {
                const char* pass = slot == 0 ? "old-password" : "second-password";
                TEST_ASSERT_EQUAL_STRING(pass, decodeObfuscatedFromStorage(mock_preferences::getString(
                    WIFI_CLIENT_NS, kNvsWifiStaSlotPassword[slot])).c_str());
                TEST_ASSERT_EQUAL_STRING(pass, boot.getWifiStaSlotPassword(slot).c_str());
            }
        }
        TEST_ASSERT_FALSE(mock_preferences::namespaceHasKey(WIFI_CLIENT_NS, kNvsWifiTxnReady));
    }
}

// A promoted SD snapshot and its NVS receipt are separate decisions. The
// existing receipt-failure test retries in RAM; these cases discard that RAM.
void backupReceiptBoundary(bool resetAfterReceipt) {
    Fixture fixture;
    const uint32_t due = fixture.manager.backupDueRevision();
    const uint32_t completedBefore = mock_preferences::getUnsigned(SETTINGS_NS_META, kNvsBackupCompletedRevision);
    fixture.manager.serviceDeferredBackup(1000);
    TEST_ASSERT_EQUAL_UINT(1, deferredSettingsBackupQueueDepthForTest());
    bool reset = false, acknowledged = false;
    if (resetAfterReceipt) {
        mock_preferences::afterWrite() = [&](const char* key) {
            if (std::strcmp(key, kNvsBackupCompletedRevision) == 0) throw fs::SimulatedReset{};
        };
    } else mock_preferences::set_fail_writes_for_key(kNvsBackupCompletedRevision);
    try { acknowledged = runDeferredSettingsBackupWriterOnceForTest(fixture.stores); }
    catch (const fs::SimulatedReset&) { reset = true; }
    clearFaults();
    TEST_ASSERT_FALSE(acknowledged);
    TEST_ASSERT_EQUAL(resetAfterReceipt, reset);
    TEST_ASSERT_EQUAL_UINT32(resetAfterReceipt ? due : completedBefore,
        mock_preferences::getUnsigned(SETTINGS_NS_META, kNvsBackupCompletedRevision));
    JsonDocument promoted;
    TEST_ASSERT_TRUE(parseBackupFile(&fixture.sd, SETTINGS_BACKUP_PATH, promoted, false));
    TEST_ASSERT_EQUAL_UINT8(33, promoted["brightness"].as<uint8_t>());
    TEST_ASSERT_EQUAL_STRING("OldNet", promoted["wifiClientSSID"].as<const char*>());
    const std::string promotedBytes = readFileToString(fixture.sd, SETTINGS_BACKUP_PATH);
    resetDeferredSettingsBackupStateForTest();
    // Boot without the SD. Failed receipt means pending, with settings NVS
    // authoritative and the detached card's already-promoted bytes untouched.
    StorageManager cardless;
    cardless.setFilesystem(&fixture.little, false);
    cardless.setLittleFS(&fixture.little);
    V1ProfileManager cardlessCatalog;
    TEST_ASSERT_TRUE(cardlessCatalog.begin(cardless));
    SettingsManager cardlessBoot{cardless, cardlessCatalog};
    cardlessBoot.load();
    assertCompleteSettings(fixture.old, cardlessBoot.get());
    TEST_ASSERT_EQUAL(!resetAfterReceipt, cardlessBoot.deferredBackupPending());
    TEST_ASSERT_EQUAL_STRING("old-password", decodeObfuscatedFromStorage(mock_preferences::getString(
        WIFI_CLIENT_NS, kNvsWifiStaSlotPassword[0])).c_str());
    TEST_ASSERT_EQUAL_STRING(promotedBytes.c_str(), readFileToString(fixture.sd, SETTINGS_BACKUP_PATH).c_str());
    resetDeferredSettingsBackupStateForTest();
    StorageManager returned;
    returned.setFilesystem(&fixture.sd, true);
    returned.setLittleFS(&fixture.little);
    V1ProfileManager returnedCatalog;
    TEST_ASSERT_TRUE(returnedCatalog.begin(returned));
    SettingsManager boot{returned, returnedCatalog};
    boot.load();
    assertCompleteSettings(fixture.old, boot.get());
    boot.serviceDeferredBackup(2000);
    TEST_ASSERT_EQUAL_UINT(resetAfterReceipt ? 0 : 1, deferredSettingsBackupQueueDepthForTest());
    if (!resetAfterReceipt) TEST_ASSERT_TRUE(runDeferredSettingsBackupWriterOnceForTest(returned));
    TEST_ASSERT_EQUAL_UINT32(due, mock_preferences::getUnsigned(SETTINGS_NS_META, kNvsBackupCompletedRevision));
    TEST_ASSERT_TRUE(parseBackupFile(&fixture.sd, SETTINGS_BACKUP_PATH, promoted, false));
    TEST_ASSERT_EQUAL_UINT8(33, promoted["brightness"].as<uint8_t>());
    fixture.readBack(false);
}

void duplicateSsid() {
    Fixture fixture;
    JsonDocument higher;
    TEST_ASSERT_TRUE(BackupPayloadBuilder::buildBackupDocument(higher, fixture.old, fixture.catalog,
        BackupPayloadBuilder::BackupTransport::SdBackup, 1000).safeToCommit);
    higher["brightness"] = 88;
    higher["wifiClientSSID"] = "DuplicateNet";
    JsonArray slots = higher["wifiStaSlots"].as<JsonArray>();
    slots.clear();
    for (int index : {0, 2}) {
        JsonObject slot = slots.add<JsonObject>();
        slot["index"] = index;
        slot["ssid"] = "DuplicateNet";
        slot["label"] = index == 0 ? "Primary" : "Secondary";
        slot["priority"] = index;
        slot["lastConnectedAtSec"] = 0;
    }
    higher["_crc32"] = BackupPayloadBuilder::computeBackupCrc32(higher);
    JsonDocument previous;
    previous["_type"] = "v1simple_backup";
    previous["_version"] = 20;
    previous["brightness"] = 61;
    previous["_crc32"] = BackupPayloadBuilder::computeBackupCrc32(previous);
    TEST_ASSERT_TRUE(validateCurrentBackupDocumentShape(higher));
    TEST_ASSERT_GREATER_THAN(backupCandidateScore(previous), backupCandidateScore(higher));
    writeJsonFile(fixture.sd, SETTINGS_BACKUP_PATH, higher);
    writeJsonFile(fixture.sd, SETTINGS_BACKUP_PREV_PATH, previous);
    JsonDocument parsed;
    TEST_ASSERT_TRUE(parseBackupFile(&fixture.sd, SETTINGS_BACKUP_PATH, parsed, false));
    TEST_ASSERT_TRUE(parseBackupFile(&fixture.sd, SETTINGS_BACKUP_PREV_PATH, parsed, false));
    const std::string primaryBytes = readFileToString(fixture.sd, SETTINGS_BACKUP_PATH);
    const std::string previousBytes = readFileToString(fixture.sd, SETTINGS_BACKUP_PREV_PATH);
    const char* selected = nullptr;
    TEST_ASSERT_TRUE(loadBestBackupDocument(&fixture.sd, parsed, &selected, false));
    TEST_ASSERT_EQUAL_STRING(SETTINGS_BACKUP_PATH, selected);
    const auto nvsBefore = mock_preferences::store();
    TEST_ASSERT_FALSE(fixture.manager.applyBackupDocument(parsed, false).success);
    TEST_ASSERT_FALSE(fixture.manager.restoreFromSD());
    // No lower-candidate apply: the usable previous file's distinct brightness
    // is absent from both A/B copies, and the full NVS store is unchanged.
    TEST_ASSERT_EQUAL_UINT(nvsBefore.size(), mock_preferences::store().size());
    for (const auto& ns : nvsBefore) {
        const auto* actual = mock_preferences::findNamespace(ns.first);
        TEST_ASSERT_NOT_NULL(actual);
        TEST_ASSERT_EQUAL_UINT(ns.second.size(), actual->size());
        for (const auto& entry : ns.second) {
            const auto* read = mock_preferences::find(ns.first, entry.first);
            TEST_ASSERT_NOT_NULL(read);
            TEST_ASSERT_EQUAL(entry.second.type, read->type);
            TEST_ASSERT_TRUE(entry.second.value == read->value);
        }
    }
    TEST_ASSERT_EQUAL_STRING(primaryBytes.c_str(), readFileToString(fixture.sd, SETTINGS_BACKUP_PATH).c_str());
    TEST_ASSERT_EQUAL_STRING(previousBytes.c_str(), readFileToString(fixture.sd, SETTINGS_BACKUP_PREV_PATH).c_str());
    fixture.readBack(false);
    // Remove only the refused primary in this disposable fixture. Production
    // selection and restore now use the retained previous file successfully.
    TEST_ASSERT_TRUE(fixture.sd.remove(SETTINGS_BACKUP_PATH));
    StorageManager restarted;
    restarted.setFilesystem(&fixture.sd, true);
    restarted.setLittleFS(&fixture.little);
    V1ProfileManager catalog;
    TEST_ASSERT_TRUE(catalog.begin(restarted));
    SettingsManager boot{restarted, catalog};
    boot.load();
    TEST_ASSERT_TRUE(boot.restoreFromSD());
    SettingsManager next{restarted, catalog};
    next.load();
    TEST_ASSERT_EQUAL_UINT8(61, next.get().brightness);
    TEST_ASSERT_EQUAL_STRING("old-password", next.getWifiStaSlotPassword(0).c_str());
    TEST_ASSERT_EQUAL_STRING(previousBytes.c_str(), readFileToString(fixture.sd, SETTINGS_BACKUP_PREV_PATH).c_str());

    // Negative control: changing only the second SSID (and its CRC) makes the
    // same exact document applicable. The refusal is specific to duplication.
    higher["wifiStaSlots"][1]["ssid"] = "DistinctNet";
    higher["_crc32"] = BackupPayloadBuilder::computeBackupCrc32(higher);
    TEST_ASSERT_TRUE(validateCurrentBackupDocumentShape(higher));
    TEST_ASSERT_TRUE(next.applyBackupDocument(higher, true).success);
    V1ProfileManager finalCatalog;
    TEST_ASSERT_TRUE(finalCatalog.begin(restarted));
    SettingsManager unique{restarted, finalCatalog};
    unique.load();
    TEST_ASSERT_EQUAL_UINT8(88, unique.get().brightness);
    TEST_ASSERT_EQUAL_STRING("DuplicateNet", unique.get().wifiStaSlots[0].ssid.c_str());
    TEST_ASSERT_EQUAL_STRING("DistinctNet", unique.get().wifiStaSlots[2].ssid.c_str());
    TEST_ASSERT_EQUAL_STRING("DistinctNet", mock_preferences::getString(
        activeNamespaceOrEmpty().c_str(), kNvsWifiStaSlotSsid[2]).c_str());
}
} // namespace persistence_faults

#define PERSISTENCE_FAULT_CASE(name, ...) void name() { persistence_faults::__VA_ARGS__; }
PERSISTENCE_FAULT_CASE(test_duplicate_ssid_wins_ranking_refuses_apply_without_fallback, duplicateSsid())
PERSISTENCE_FAULT_CASE(test_reset_after_staging_valid_erase, settingsEraseBoundary(kNvsValid, false))
PERSISTENCE_FAULT_CASE(test_reset_after_staging_commit_erase, settingsEraseBoundary(kNvsCommittedGeneration, false))
PERSISTENCE_FAULT_CASE(test_reset_after_staging_clear, settingsEraseBoundary("clear", false))
PERSISTENCE_FAULT_CASE(test_failed_staging_erase_and_clear_preserve_authority, settingsEraseBoundary("clear", true))
PERSISTENCE_FAULT_CASE(test_reset_after_restore_preparing_blob, journalOwnerBoundary(1))
PERSISTENCE_FAULT_CASE(test_reset_after_restore_pending_blob, journalOwnerBoundary(2))
PERSISTENCE_FAULT_CASE(test_reset_after_restore_rolled_back_blob, journalOwnerBoundary(3, true))
PERSISTENCE_FAULT_CASE(test_restore_commit_reset_retains_new_cross_store_state, restoreCommitOrCleanup(false, false))
PERSISTENCE_FAULT_CASE(test_restore_journal_remove_reset_is_cleanup_only, restoreCommitOrCleanup(true, false))
PERSISTENCE_FAULT_CASE(test_restore_journal_remove_failure_acknowledges_durable_commit, restoreCommitOrCleanup(true, true))
PERSISTENCE_FAULT_CASE(test_forget_reset_after_first_password_erase_restores_all_slots, forgetEraseBoundary(false))
PERSISTENCE_FAULT_CASE(test_forget_reset_after_ready_erase_keeps_committed_forget, forgetEraseBoundary(true))
PERSISTENCE_FAULT_CASE(test_restore_sd_witness_write_failure, journalFileBoundary(false, "/v1restore_transaction.card", "fail"))
PERSISTENCE_FAULT_CASE(test_restore_sd_journal_write_failure, journalFileBoundary(false, RESTORE_TRANSACTION_TMP_PATH, "fail"))
PERSISTENCE_FAULT_CASE(test_restore_littlefs_journal_write_failure, journalFileBoundary(true, RESTORE_TRANSACTION_TMP_PATH, "fail"))
PERSISTENCE_FAULT_CASE(test_reset_after_sd_witness_write, journalFileBoundary(false, "/v1restore_transaction.card", "write"))
PERSISTENCE_FAULT_CASE(test_reset_after_sd_journal_write, journalFileBoundary(false, RESTORE_TRANSACTION_TMP_PATH, "write"))
PERSISTENCE_FAULT_CASE(test_reset_after_littlefs_journal_write, journalFileBoundary(true, RESTORE_TRANSACTION_TMP_PATH, "write"))
PERSISTENCE_FAULT_CASE(test_reset_after_sd_journal_flush, journalFileBoundary(false, RESTORE_TRANSACTION_TMP_PATH, "flush"))
PERSISTENCE_FAULT_CASE(test_reset_after_littlefs_journal_close, journalFileBoundary(true, RESTORE_TRANSACTION_TMP_PATH, "close"))
PERSISTENCE_FAULT_CASE(test_promoted_backup_failed_receipt_reboots_pending_and_converges_on_card_return, backupReceiptBoundary(false))
PERSISTENCE_FAULT_CASE(test_promoted_backup_receipt_reset_reboots_complete_without_rewrite, backupReceiptBoundary(true))
#undef PERSISTENCE_FAULT_CASE
