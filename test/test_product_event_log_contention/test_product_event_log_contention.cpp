#include <unity.h>

#include <atomic>
#include <chrono>
#include <filesystem>
#include <fstream>
#include <mutex>
#include <string>
#include <thread>

#include "../mocks/storage_manager.h"
#include "../../src/modules/event_log/product_event_csv.cpp"
#include "../../src/modules/event_log/product_event_log.cpp"

unsigned long mockMillis = 0;
unsigned long mockMicros = 0;

namespace {
const auto root = std::filesystem::temp_directory_path() / "v1simple_product_event_contention_test";
std::timed_mutex sdMutex;
std::atomic<uint32_t> timedOut{0};
std::atomic<uint32_t> blockingTakes{0};
std::atomic<bool> writerReachedSd{false};

int takeSd(SemaphoreHandle_t, TickType_t ticks) {
    writerReachedSd.store(true, std::memory_order_release);
    if (ticks == portMAX_DELAY) {
        blockingTakes.fetch_add(1);
        sdMutex.lock();
        return pdTRUE;
    }
    if (sdMutex.try_lock_for(std::chrono::milliseconds(ticks))) return pdTRUE;
    timedOut.fetch_add(1);
    return pdFALSE;
}
int giveSd(SemaphoreHandle_t) { sdMutex.unlock(); return pdTRUE; }

bool waitForWriterSd() {
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(2);
    while (!writerReachedSd.load(std::memory_order_acquire)) {
        if (std::chrono::steady_clock::now() >= deadline) return false;
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    return true;
}

StorageManager makeStorage(fs::FS& filesystem) {
    StorageManager storage;
    storage.reset();
    storage.setFilesystem(&filesystem, true);
    return storage;
}
std::string readEvents(uint32_t boot) {
    std::ifstream input(root / "events" / ("events_" + std::to_string(boot) + ".csv"), std::ios::binary);
    return std::string(std::istreambuf_iterator<char>(input), std::istreambuf_iterator<char>());
}
size_t occurrences(const std::string& value, const std::string& wanted) {
    size_t total = 0;
    for (size_t at = 0; (at = value.find(wanted, at)) != std::string::npos; at += wanted.size()) ++total;
    return total;
}
} // namespace

void setUp() {
    std::error_code error;
    std::filesystem::remove_all(root, error);
    std::filesystem::create_directories(root, error);
    mockMillis = 0;
    mockMicros = 0;
    HealthCounters::reset();
    mock_reset_queue_create_state();
    mock_reset_task_create_state();
    mock_reset_task_delete_state();
    mock_reset_task_notify_state();
    mock_reset_semaphore_state();
    StorageManager::resetMockSdLockState();
    fs::mock_reset_fs_write_budget();
    fs::mock_reset_fs_remove_state();
    fs::mock_reset_fs_open_state();
    StorageDirectoryTest::reset();
    timedOut.store(0);
    blockingTakes.store(0);
    writerReachedSd.store(false);
    g_mock_semaphore_state.takeHook = takeSd;
    g_mock_semaphore_state.giveHook = giveSd;
}
void tearDown() {
    g_mock_semaphore_state.takeHook = nullptr;
    g_mock_semaphore_state.giveHook = nullptr;
}

void test_identical_warning_control_records_one_begin_and_end() {
    fs::FS filesystem(root);
    StorageManager storage = makeStorage(filesystem);
    ProductEventLog log;
    TEST_ASSERT_TRUE(log.begin(51, storage));
    const AlertData alert = AlertData::create(BAND_K, DIR_FRONT, 4, 0, 24150);
    for (unsigned i = 0; i < 20; ++i) log.observeV1Table(&alert, 1, 0, 100 + i * 150);
    log.observeV1Table(nullptr, 0, 0, 3100);
    log.requestStopForTest(3101);
    log.runWriterTaskForTest();
    const auto csv = readEvents(51);
    const auto drops = HealthCounters::eventDrops();
    const auto stopped = log.stopAndFlush(3102, 0);
    log.resetForTest();
    TEST_ASSERT_TRUE(stopped);
    TEST_ASSERT_EQUAL_UINT32(0, drops);
    TEST_ASSERT_EQUAL_UINT32(1, occurrences(csv, ",V1,BEGIN,"));
    TEST_ASSERT_EQUAL_UINT32(1, occurrences(csv, ",V1,END,"));
    TEST_ASSERT_EQUAL_UINT32(0, timedOut.load());
}

void test_catalog_lock_longer_than_writer_deadline_preserves_begin_and_writer() {
    fs::FS filesystem(root);
    StorageManager storage = makeStorage(filesystem);
    ProductEventLog log;
    TEST_ASSERT_TRUE(log.begin(51, storage));
    std::atomic<bool> writerDone{false};
    const auto started = std::chrono::steady_clock::now();
    StorageManager::SDLockBlocking catalog(storage.getSDMutex());
    TEST_ASSERT_TRUE(catalog);
    writerReachedSd.store(false);
    const AlertData alert = AlertData::create(BAND_K, DIR_FRONT, 4, 0, 24150);
    for (unsigned i = 0; i < 20; ++i) log.observeV1Table(&alert, 1, 0, 100 + i * 150);
    std::thread writer([&] {
        log.runWriterTaskForTest();
        writerDone.store(true, std::memory_order_release);
    });
    const bool reachedSd = waitForWriterSd();
    std::this_thread::sleep_for(std::chrono::milliseconds(350));
    const bool finishedWhileCatalogOwned = writerDone.load(std::memory_order_acquire);
    const bool enabledWhileCatalogOwned = log.enabled();
    const uint32_t dropsWhileCatalogOwned = HealthCounters::eventDrops();
    // Finish after the BEGIN is either written or retained in its writer. This
    // queues the ordinary END without adding any additional warning changes.
    log.requestStopForTest(3100);
    catalog.release();
    writer.join();
    const auto elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now()-started).count();
    const auto csv = readEvents(51);
    const auto drops = HealthCounters::eventDrops();
    const bool stopped = log.stopAndFlush(3102, 0);
    const bool acceptingAfter = log.accepting();
    const bool resumed = log.resumeAfterAbortedShutdown(0);
    printf("CONTENTION wait_ms=%lld writer_finished_while_held=%d enabled_while_held=%d drops_while_held=%lu timed_out=%lu blocking_takes=%lu begin_rows=%lu end_rows=%lu drops=%lu stopped=%d resumed=%d accepting_after=%d\n",
           static_cast<long long>(elapsed), finishedWhileCatalogOwned, enabledWhileCatalogOwned,
           static_cast<unsigned long>(dropsWhileCatalogOwned), static_cast<unsigned long>(timedOut.load()),
           static_cast<unsigned long>(blockingTakes.load()), static_cast<unsigned long>(occurrences(csv, ",V1,BEGIN,")),
           static_cast<unsigned long>(occurrences(csv, ",V1,END,")), static_cast<unsigned long>(drops), stopped, resumed, acceptingAfter);
    log.resetForTest();
    TEST_ASSERT_TRUE(reachedSd);
    TEST_ASSERT_FALSE(finishedWhileCatalogOwned);
    TEST_ASSERT_TRUE(enabledWhileCatalogOwned);
    TEST_ASSERT_EQUAL_UINT32(0, dropsWhileCatalogOwned);
    TEST_ASSERT_EQUAL_UINT32(0, timedOut.load());
    TEST_ASSERT_EQUAL_UINT32(0, drops);
    TEST_ASSERT_TRUE(stopped);
    TEST_ASSERT_TRUE(resumed);
    TEST_ASSERT_EQUAL_UINT32(1, occurrences(csv, ",V1,BEGIN,"));
    TEST_ASSERT_EQUAL_UINT32(1, occurrences(csv, ",V1,END,"));
}


void test_forced_timeout_is_bounded_then_finishes_one_row_and_counts_pending_end() {
    fs::FS filesystem(root);
    StorageManager storage = makeStorage(filesystem);
    ProductEventLog log;
    TEST_ASSERT_TRUE(log.begin(51, storage));
    StorageManager::SDLockBlocking catalog(storage.getSDMutex());
    TEST_ASSERT_TRUE(catalog);
    writerReachedSd.store(false);
    const AlertData alert = AlertData::create(BAND_K, DIR_FRONT, 4, 0, 24150);
    log.observeV1Table(&alert, 1, 0, 100);
    std::thread writer([&] { log.runWriterTaskForTest(); });
    const bool reachedSd = waitForWriterSd();
    const auto started = std::chrono::steady_clock::now();
    const bool stoppedBeforeRelease = log.stopAndFlush(101, 0);
    const auto elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now()-started).count();
    const bool ownsUntilRelease = !log.writerStopped();
    const bool admissionClosed = !log.accepting();
    const bool resumeBefore = log.resumeAfterAbortedShutdown(0);
    std::this_thread::sleep_for(std::chrono::milliseconds(300));
    const bool ownsAfterOldDeadline = !log.writerStopped();
    catalog.release();
    writer.join();
    const bool stoppedAfterRelease = log.stopAndFlush(102, 0);
    const bool resumeAfter = log.resumeAfterAbortedShutdown(0);
    const auto csv = readEvents(51);
    const auto drops = HealthCounters::eventDrops();
    const auto shutdownFailures = HealthCounters::eventShutdownFailures();
    log.resetForTest();
    TEST_ASSERT_TRUE(reachedSd);
    TEST_ASSERT_FALSE(stoppedBeforeRelease);
    TEST_ASSERT_LESS_THAN_INT64(100, elapsed);
    TEST_ASSERT_TRUE(ownsUntilRelease);
    TEST_ASSERT_TRUE(ownsAfterOldDeadline);
    TEST_ASSERT_TRUE(admissionClosed);
    TEST_ASSERT_TRUE(stoppedAfterRelease);
    TEST_ASSERT_FALSE(resumeBefore);
    TEST_ASSERT_FALSE(resumeAfter);
    TEST_ASSERT_EQUAL_UINT32(1, occurrences(csv, ",V1,BEGIN,"));
    TEST_ASSERT_EQUAL_UINT32(0, occurrences(csv, ",V1,END,"));
    TEST_ASSERT_EQUAL_UINT32(1, drops); // Only the queued END was discarded.
    TEST_ASSERT_EQUAL_UINT32(1, shutdownFailures);
}

void test_idle_flush_waits_for_catalog_without_disabling_writer() {
    fs::FS filesystem(root);
    StorageManager storage = makeStorage(filesystem);
    ProductEventLog log;
    TEST_ASSERT_TRUE(log.begin(51, storage));
    const AlertData alert = AlertData::create(BAND_K, DIR_FRONT, 4, 0, 24150);
    log.observeV1Table(&alert, 1, 0, 100);
    TEST_ASSERT_TRUE(log.drainOneForTest());
    StorageManager::SDLockBlocking catalog(storage.getSDMutex());
    TEST_ASSERT_TRUE(catalog);
    mockMillis = 6000; // Make the already dirty file's ordinary idle flush due.
    writerReachedSd.store(false);
    std::atomic<bool> finished{false};
    std::thread writer([&] { log.runWriterTaskForTest(); finished.store(true); });
    const bool reachedSd = waitForWriterSd();
    std::this_thread::sleep_for(std::chrono::milliseconds(350));
    const bool healthyWhileBlocked = log.enabled() && !finished.load() && !log.writerStopped();
    const auto dropsBefore = HealthCounters::eventDrops();
    log.requestStopForTest(6100);
    catalog.release();
    writer.join();
    const bool stopped = log.stopAndFlush(6101, 0);
    const bool resumed = log.resumeAfterAbortedShutdown(0);
    const auto csv = readEvents(51);
    const auto drops = HealthCounters::eventDrops();
    log.resetForTest();
    TEST_ASSERT_TRUE(reachedSd);
    TEST_ASSERT_TRUE(healthyWhileBlocked);
    TEST_ASSERT_EQUAL_UINT32(0, timedOut.load());
    TEST_ASSERT_EQUAL_UINT32(0, dropsBefore);
    TEST_ASSERT_EQUAL_UINT32(0, drops);
    TEST_ASSERT_TRUE(stopped);
    TEST_ASSERT_TRUE(resumed);
    TEST_ASSERT_EQUAL_UINT32(1, occurrences(csv, ",V1,BEGIN,"));
    TEST_ASSERT_EQUAL_UINT32(1, occurrences(csv, ",V1,END,"));
}

void test_queued_overflow_during_blocked_write_stays_explicit_and_ordered() {
    fs::FS filesystem(root);
    StorageManager storage = makeStorage(filesystem);
    ProductEventLog log;
    TEST_ASSERT_TRUE(log.begin(51, storage));
    StorageManager::SDLockBlocking catalog(storage.getSDMutex());
    TEST_ASSERT_TRUE(catalog);
    writerReachedSd.store(false);
    const AlertData alert = AlertData::create(BAND_K, DIR_FRONT, 4, 0, 24150);
    log.observeV1Table(&alert, 1, 0, 100);
    std::thread writer([&] { log.runWriterTaskForTest(); });
    const bool reachedSd = waitForWriterSd();
    ProductEvent event{};
    event.source = ProductEventSource::V1;
    event.kind = ProductEventKind::CHANGE_EVENT;
    event.id = 1;
    event.data.v1.count = 1;
    event.data.v1.alerts[0] = ProductV1Alert{24150, BAND_K, DIR_FRONT, 4, 0, 1};
    bool accepted = true;
    for (unsigned i = 0; i < ProductEventLog::kQueueCapacity; ++i) {
        event.ms = 200 + i;
        event.sequence = 2 + i;
        accepted = log.enqueueForTest(event) && accepted;
    }
    event.ms = 299;
    event.sequence = 10;
    const bool extraAccepted = log.enqueueForTest(event);
    // The full queue also rejects the synthetic stop END; both are explicit GAP.
    log.requestStopForTest(300);
    catalog.release();
    writer.join();
    const auto csv = readEvents(51);
    const auto drops = HealthCounters::eventDrops();
    log.resetForTest();
    TEST_ASSERT_TRUE(reachedSd);
    TEST_ASSERT_TRUE(accepted);
    TEST_ASSERT_FALSE(extraAccepted);
    TEST_ASSERT_EQUAL_UINT32(2, drops);
    TEST_ASSERT_EQUAL_UINT32(1, occurrences(csv, ",SYS,GAP,"));
    TEST_ASSERT_NOT_EQUAL(std::string::npos, csv.find("lost=2;first_ms=299;last_ms=300"));
    TEST_ASSERT_EQUAL_UINT32(1, occurrences(csv, ",V1,BEGIN,"));
    TEST_ASSERT_EQUAL_UINT32(ProductEventLog::kQueueCapacity, occurrences(csv, ",V1,CHANGE,"));
    for (unsigned i = 0; i < ProductEventLog::kQueueCapacity; ++i) {
        const auto position = csv.find(std::to_string(200 + i) + ",V1,CHANGE,");
        TEST_ASSERT_NOT_EQUAL(std::string::npos, position);
        if (i > 0) TEST_ASSERT_GREATER_THAN_UINT32(csv.find(std::to_string(199 + i) + ",V1,CHANGE,"), position);
    }
}


void check_final_flush_or_close_waits_before_publication(bool dirty) {
    fs::FS filesystem(root);
    StorageManager storage = makeStorage(filesystem);
    ProductEventLog log;
    TEST_ASSERT_TRUE(log.begin(51, storage));
    ProductEvent event{};
    event.source = ProductEventSource::V1;
    event.kind = dirty ? ProductEventKind::CHANGE_EVENT : ProductEventKind::END;
    event.id = 1;
    event.sequence = 1;
    event.ms = 100;
    TEST_ASSERT_TRUE(log.enqueueForTest(event));
    TEST_ASSERT_TRUE(log.drainOneForTest());
    // The builder has no live encounter, so stopping adds no event. The dirty
    // case blocks at final flush; the already flushed END blocks at close.
    log.requestStopForTest(200);
    StorageManager::SDLockBlocking catalog(storage.getSDMutex());
    TEST_ASSERT_TRUE(catalog);
    writerReachedSd.store(false);
    std::atomic<bool> finished{false};
    std::thread writer([&] { log.runWriterTaskForTest(); finished.store(true); });
    const bool reachedSd = waitForWriterSd();
    std::this_thread::sleep_for(std::chrono::milliseconds(350));
    const bool ownsUntilRelease = !log.writerStopped() && !finished.load();
    catalog.release();
    writer.join();
    const bool stoppedAfterRelease = log.stopAndFlush(201, 0);
    const auto drops = HealthCounters::eventDrops();
    const auto failures = HealthCounters::eventShutdownFailures();
    const bool subsequentStorageAvailable = sdMutex.try_lock();
    if (subsequentStorageAvailable) sdMutex.unlock();
    log.resetForTest();
    TEST_ASSERT_TRUE(reachedSd);
    TEST_ASSERT_TRUE(ownsUntilRelease);
    TEST_ASSERT_TRUE(stoppedAfterRelease);
    TEST_ASSERT_TRUE(subsequentStorageAvailable);
    TEST_ASSERT_EQUAL_UINT32(0, drops);
    TEST_ASSERT_EQUAL_UINT32(0, failures);
    TEST_ASSERT_EQUAL_UINT32(0, timedOut.load());
}
void test_final_flush_waits_without_early_stopped_publication() {
    check_final_flush_or_close_waits_before_publication(true);
}
void test_final_close_waits_without_early_stopped_publication() {
    check_final_flush_or_close_waits_before_publication(false);
}


void test_boot_retention_admission_keeps_its_timed_lock() {
    fs::FS filesystem(root);
    StorageManager storage = makeStorage(filesystem);
    ProductEventLog log;
    StorageManager::SDLockBlocking catalog(storage.getSDMutex());
    TEST_ASSERT_TRUE(catalog);
    const auto started = std::chrono::steady_clock::now();
    const bool admitted = log.begin(51, storage);
    const auto elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now()-started).count();
    catalog.release();
    const auto timeouts = timedOut.load();
    const bool stopped = log.writerStopped();
    const bool enabled = log.enabled();
    log.resetForTest();
    TEST_ASSERT_FALSE(admitted);
    TEST_ASSERT_TRUE(stopped);
    TEST_ASSERT_FALSE(enabled);
    TEST_ASSERT_EQUAL_UINT32(1, timeouts);
    TEST_ASSERT_GREATER_OR_EQUAL_INT64(240, elapsed);
    TEST_ASSERT_LESS_THAN_INT64(1000, elapsed);
}

int main(int, char**) {
    UNITY_BEGIN();
    RUN_TEST(test_identical_warning_control_records_one_begin_and_end);
    RUN_TEST(test_catalog_lock_longer_than_writer_deadline_preserves_begin_and_writer);
    RUN_TEST(test_forced_timeout_is_bounded_then_finishes_one_row_and_counts_pending_end);
    RUN_TEST(test_idle_flush_waits_for_catalog_without_disabling_writer);
    RUN_TEST(test_queued_overflow_during_blocked_write_stays_explicit_and_ordered);
    RUN_TEST(test_final_flush_waits_without_early_stopped_publication);
    RUN_TEST(test_final_close_waits_without_early_stopped_publication);
    RUN_TEST(test_boot_retention_admission_keeps_its_timed_lock);
    return UNITY_END();
}
