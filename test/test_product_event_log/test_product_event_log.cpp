#include <unity.h>

#include <atomic>
#include <filesystem>
#include <fstream>
#include <string>
#include <thread>

#include "../mocks/storage_manager.h"
#include "../../src/modules/event_log/product_event_csv.cpp"
#include "../../src/modules/event_log/product_event_log.cpp"
#include "../../src/modules/health/health_journal.cpp"
#include "../mocks/WebServer.h"
#include "../../src/modules/wifi/wifi_system_api_service.cpp"

unsigned long mockMillis = 0;
unsigned long mockMicros = 0;

namespace {

const std::filesystem::path root = std::filesystem::temp_directory_path() / "v1simple_product_event_log_test";

StorageManager makeStorage(fs::FS& filesystem) {
    StorageManager storage;
    storage.reset();
    storage.setFilesystem(&filesystem, true);
    return storage;
}

ProductEvent endEvent(uint32_t ms) {
    ProductEvent event{};
    event.ms = ms;
    event.source = ProductEventSource::V1;
    event.kind = ProductEventKind::END;
    event.id = 1;
    event.sequence = 2;
    return event;
}

ProductEvent multiRowEvent(uint32_t ms) {
    ProductEvent event{};
    event.ms = ms;
    event.source = ProductEventSource::V1;
    event.kind = ProductEventKind::BEGIN;
    event.id = 1;
    event.sequence = 1;
    event.data.v1.count = 2;
    event.data.v1.alerts[0] = ProductV1Alert{34700, 2, 1, 8, 0, 1};
    event.data.v1.alerts[1] = ProductV1Alert{24150, 1, 2, 0, 4, 0};
    return event;
}

constexpr char multiRowRecord[] =
    "500,V1,BEGIN,1,1,0,2,band=Ka;freq=34700;dir=F;front=8;rear=0;priority=1\n"
    "500,V1,BEGIN,1,1,1,2,band=Laser;freq=24150;dir=S;front=0;rear=4;priority=0\n";

std::string readEventFile(uint32_t bootId) {
    std::ifstream input(root / "events" / ("events_" + std::to_string(bootId) + ".csv"), std::ios::binary);
    return std::string((std::istreambuf_iterator<char>(input)), std::istreambuf_iterator<char>());
}

size_t retainedFileBytes() {
    size_t bytes = 0;
    for (const auto& entry : std::filesystem::directory_iterator(root / "events")) {
        if (entry.is_regular_file() && entry.path().extension() == ".csv") {
            bytes += entry.file_size();
        }
    }
    return bytes;
}

size_t serializedBytes(const ProductEvent& event) {
    size_t bytes = 0;
    char row[256];
    for (size_t item = 0; item < productEventRowCount(event); ++item) {
        bytes += serializeProductEventRow(event, item, row, sizeof(row));
    }
    return bytes;
}

void writeSizedPriorFile(size_t size, uint32_t bootId = 1) {
    const std::filesystem::path events = root / "events";
    std::filesystem::create_directories(events);
    std::ofstream output(events / ("events_" + std::to_string(bootId) + ".csv"), std::ios::binary);
    if (size > 0) {
        output.seekp(static_cast<std::streamoff>(size - 1));
        output.put('x');
    }
}

} // namespace

void setUp() {
    std::error_code error;
    std::filesystem::remove_all(root, error);
    std::filesystem::create_directories(root, error);
    HealthCounters::reset();
    mock_reset_queue_create_state();
    mock_reset_task_create_state();
    mock_reset_task_delete_state();
    mock_reset_task_notify_state();
    StorageManager::resetMockSdLockState();
    fs::mock_reset_fs_write_budget();
    fs::mock_reset_fs_remove_state();
    fs::mock_reset_fs_open_state();
    StorageDirectoryTest::reset();
}
void tearDown() {}

void test_sd_locks_use_the_requested_timeout_and_release_only_once() {
    mock_reset_semaphore_state();
    StorageManager storage;
    auto mutex = storage.getSDMutex();
    {
        StorageManager::SDTryLock missing(nullptr);
        TEST_ASSERT_FALSE(missing);
        TEST_ASSERT_EQUAL_UINT32(0, g_mock_semaphore_state.takeCalls);
    }
    {
        StorageManager::SDLockBlocking lock(mutex);
        TEST_ASSERT_TRUE(lock);
        TEST_ASSERT_EQUAL_UINT32(portMAX_DELAY, g_mock_semaphore_state.lastTakeTimeout);
        lock.release();
        TEST_ASSERT_FALSE(lock);
    }
    TEST_ASSERT_EQUAL_UINT32(1, g_mock_semaphore_state.giveCalls);
    {
        StorageManager::SDLockTimed lock(mutex, 23);
        TEST_ASSERT_TRUE(lock);
        TEST_ASSERT_EQUAL_UINT32(pdMS_TO_TICKS(23), g_mock_semaphore_state.lastTakeTimeout);
    }
    mock_queue_semaphore_take_result(pdFALSE);
    {
        StorageManager::SDTryLock lock(mutex);
        TEST_ASSERT_FALSE(lock);
        TEST_ASSERT_EQUAL_UINT32(0, g_mock_semaphore_state.lastTakeTimeout);
    }
    TEST_ASSERT_EQUAL_UINT32(2, g_mock_semaphore_state.giveCalls);
}

void test_start_creates_one_self_owned_writer() {
    fs::FS filesystem(root);
    StorageManager storage = makeStorage(filesystem);
    ProductEventLog log;

    TEST_ASSERT_TRUE(log.begin(9, storage));
    TEST_ASSERT_FALSE(log.writerStopped());
    TEST_ASSERT_TRUE(log.enabled());
    TEST_ASSERT_TRUE(log.accepting());
    TEST_ASSERT_EQUAL_UINT32(1, g_mock_task_create_state.standardCalls);
    TEST_ASSERT_NULL(g_mock_task_create_state.lastTaskHandleOutput);
    TEST_ASSERT_EQUAL_UINT32(0, g_mock_task_notify_state.giveCalls);
    log.resetForTest();
}

void test_queue_is_single_static_bounded_and_full_coalesces_gap() {
    fs::FS filesystem(root);
    StorageManager storage = makeStorage(filesystem);
    ProductEventLog log;
    TEST_ASSERT_TRUE(log.begin(10, storage));
    TEST_ASSERT_EQUAL_UINT32(1, g_mock_queue_create_state.staticCalls);
    TEST_ASSERT_EQUAL_UINT32(0, g_mock_queue_create_state.dynamicCalls);
    TEST_ASSERT_LESS_OR_EQUAL_UINT32(2048, ProductEventLog::kQueueStorageBytes);

    for (size_t i = 0; i < ProductEventLog::kQueueCapacity; ++i) {
        ProductEvent event = endEvent(static_cast<uint32_t>(100 + i));
        TEST_ASSERT_TRUE(log.enqueueForTest(event));
    }
    TEST_ASSERT_FALSE(log.enqueueForTest(endEvent(999)));
    TEST_ASSERT_EQUAL_UINT32(1, HealthCounters::eventDrops());
    ProductEvent gap{};
    TEST_ASSERT_TRUE(log.takeGapForTest(gap));
    TEST_ASSERT_EQUAL_UINT32(1, gap.data.gap.lost);
    TEST_ASSERT_EQUAL_UINT32(999, gap.data.gap.firstMs);
    TEST_ASSERT_EQUAL_UINT32(999, gap.data.gap.lastMs);
    log.resetForTest();
}

void test_gap_preserves_zero_timestamp_at_clock_wrap() {
    ProductEventLog log;
    TEST_ASSERT_FALSE(log.enqueueForTest(endEvent(0)));
    TEST_ASSERT_FALSE(log.enqueueForTest(endEvent(1)));
    ProductEvent gap{};
    TEST_ASSERT_TRUE(log.takeGapForTest(gap));
    TEST_ASSERT_EQUAL_UINT32(2, gap.data.gap.lost);
    TEST_ASSERT_EQUAL_UINT32(0, gap.data.gap.firstMs);
    TEST_ASSERT_EQUAL_UINT32(1, gap.data.gap.lastMs);
    TEST_ASSERT_FALSE(log.takeGapForTest(gap));
}

void test_concurrent_queue_drops_keep_count_and_time_range_together() {
    fs::FS filesystem(root);
    StorageManager storage = makeStorage(filesystem);
    ProductEventLog log;
    TEST_ASSERT_TRUE(log.begin(10, storage));
    for (size_t i = 0; i < ProductEventLog::kQueueCapacity; ++i) {
        TEST_ASSERT_TRUE(log.enqueueForTest(endEvent(100 + i)));
    }

    constexpr uint32_t firstMs = 1000;
    constexpr uint32_t drops = 200000;
    std::atomic<bool> done{false};
    bool allRejected = true;
    std::thread producer([&]() {
        for (uint32_t i = 0; i < drops; ++i) {
            if (log.enqueueForTest(endEvent(firstMs + i))) allRejected = false;
            if (i % 7 == 0) std::this_thread::yield();
        }
        done.store(true, std::memory_order_release);
    });

    uint32_t total = 0;
    uint32_t invalid = 0;
    auto consume = [&]() {
        ProductEvent gap{};
        if (!log.takeGapForTest(gap)) return;
        // Every row must describe exactly its contiguous group of rejected
        // inputs, with no timestamps taken from either neighboring group.
        if (gap.data.gap.firstMs != firstMs + total ||
            gap.data.gap.lastMs != firstMs + total + gap.data.gap.lost - 1 ||
            gap.ms != gap.data.gap.lastMs) ++invalid;
        total += gap.data.gap.lost;
    };
    while (!done.load(std::memory_order_acquire)) consume();
    producer.join();
    consume();
    log.resetForTest();
    TEST_ASSERT_TRUE(allRejected);
    TEST_ASSERT_EQUAL_UINT32(drops, total);
    TEST_ASSERT_EQUAL_UINT32(drops, HealthCounters::eventDrops());
    TEST_ASSERT_EQUAL_UINT32(0, invalid);
}

void test_event_file_is_lazy_and_uses_exact_combined_schema() {
    fs::FS filesystem(root);
    StorageManager storage = makeStorage(filesystem);
    ProductEventLog log;
    TEST_ASSERT_TRUE(log.begin(11, storage));
    TEST_ASSERT_FALSE(std::filesystem::exists(root / "events" / "events_11.csv"));
    TEST_ASSERT_TRUE(log.enqueueForTest(endEvent(500)));
    TEST_ASSERT_TRUE(log.drainOneForTest());

    std::ifstream input(root / "events" / "events_11.csv", std::ios::binary);
    const std::string contents((std::istreambuf_iterator<char>(input)), std::istreambuf_iterator<char>());
    TEST_ASSERT_EQUAL_STRING("# product_event_schema=1\n"
                             "ms,source,event,id,sequence,item,count,payload\n"
                             "500,V1,END,1,2,0,1,state=EMPTY\n",
                             contents.c_str());
    log.resetForTest();
}

void test_first_write_failure_disables_writer_without_retry() {
    fs::FS filesystem(root);
    StorageManager storage = makeStorage(filesystem);
    ProductEventLog log;
    TEST_ASSERT_TRUE(log.begin(12, storage));
    fs::mock_set_fs_write_budget(0);
    TEST_ASSERT_TRUE(log.enqueueForTest(endEvent(600)));
    TEST_ASSERT_FALSE(log.drainOneForTest());
    TEST_ASSERT_FALSE(log.enabled());
    TEST_ASSERT_FALSE(log.accepting());
    TEST_ASSERT_EQUAL_UINT32(1, HealthCounters::eventDrops());
    TEST_ASSERT_FALSE(log.enqueueForTest(endEvent(700)));
    TEST_ASSERT_EQUAL_UINT32(2, HealthCounters::eventDrops());
    log.resetForTest();
}

void test_stop_before_begin_is_successful_and_idempotent() {
    ProductEventLog log;

    TEST_ASSERT_TRUE(log.stopAndFlush(10, 0));
    TEST_ASSERT_TRUE(log.stopAndFlush(11, 0));
    TEST_ASSERT_TRUE(log.writerStopped());
    TEST_ASSERT_FALSE(log.accepting());
    TEST_ASSERT_EQUAL_UINT32(0, HealthCounters::eventShutdownFailures());
}

void test_storage_and_initialization_failures_are_already_stopped() {
    fs::FS filesystem(root);
    StorageManager unavailable;
    unavailable.reset();
    ProductEventLog noStorage;
    TEST_ASSERT_FALSE(noStorage.begin(20, unavailable));
    TEST_ASSERT_TRUE(noStorage.stopAndFlush(100, 0));

    StorageManager storage = makeStorage(filesystem);
    ProductEventLog taskCreateFailure;
    g_mock_task_create_state.failStandard = true;
    TEST_ASSERT_FALSE(taskCreateFailure.begin(21, storage));
    TEST_ASSERT_TRUE(taskCreateFailure.stopAndFlush(101, 0));
    TEST_ASSERT_TRUE(taskCreateFailure.stopAndFlush(102, 0));
    TEST_ASSERT_TRUE(taskCreateFailure.writerStopped());
}

void test_runtime_writer_failure_releases_product_shutdown() {
    fs::FS filesystem(root);
    StorageManager storage = makeStorage(filesystem);
    ProductEventLog log;
    TEST_ASSERT_TRUE(log.begin(22, storage));
    fs::mock_set_fs_write_budget(0);
    TEST_ASSERT_TRUE(log.enqueueForTest(endEvent(600)));

    log.runWriterForTest();

    TEST_ASSERT_TRUE(log.writerStopped());
    TEST_ASSERT_FALSE(log.enabled());
    TEST_ASSERT_TRUE(log.stopAndFlush(700, 0));
    TEST_ASSERT_TRUE(log.stopAndFlush(701, 0));
    TEST_ASSERT_EQUAL_UINT32(1, HealthCounters::eventShutdownFailures());
    log.resetForTest();
}

void test_live_writer_timeout_closes_admission_and_later_releases() {
    fs::FS filesystem(root);
    StorageManager storage = makeStorage(filesystem);
    ProductEventLog log;
    TEST_ASSERT_TRUE(log.begin(23, storage));
    TEST_ASSERT_TRUE(log.enqueueForTest(endEvent(600)));

    TEST_ASSERT_FALSE(log.stopAndFlush(700, 0));
    TEST_ASSERT_FALSE(log.accepting());
    TEST_ASSERT_FALSE(log.enabled());
    TEST_ASSERT_EQUAL_UINT32(0, g_mock_task_notify_state.giveCalls);
    TEST_ASSERT_FALSE(log.enqueueForTest(endEvent(701)));

    log.runWriterForTest();
    TEST_ASSERT_TRUE(log.writerStopped());
    TEST_ASSERT_TRUE(log.stopAndFlush(702, 0));
    TEST_ASSERT_EQUAL_UINT32(1, HealthCounters::eventShutdownFailures());
    log.resetForTest();
}

void test_concurrent_stop_flush_publishes_file_before_confirmation() {
    fs::FS filesystem(root);
    StorageManager storage = makeStorage(filesystem);
    ProductEventLog log;
    TEST_ASSERT_TRUE(log.begin(24, storage));
    const AlertData alert = AlertData::create(BAND_KA, DIR_FRONT, 8, 0, 34700);
    log.observeV1Table(&alert, 1, 0, 600);

    std::atomic<bool> writerStarted{false};
    std::thread writer([&]() {
        writerStarted.store(true, std::memory_order_release);
        log.runWriterTaskForTest();
    });
    while (!writerStarted.load(std::memory_order_acquire)) {
        std::this_thread::yield();
    }

    const bool stopped = log.stopAndFlush(700, 1000);
    writer.join();

    TEST_ASSERT_TRUE(stopped);
    TEST_ASSERT_TRUE(log.writerStopped());
    TEST_ASSERT_EQUAL_UINT32(1, g_mock_task_delete_state.standardCalls);
    TEST_ASSERT_EQUAL_UINT32(0, g_mock_task_notify_state.giveCalls);
    std::ifstream input(root / "events" / "events_24.csv", std::ios::binary);
    const std::string contents((std::istreambuf_iterator<char>(input)), std::istreambuf_iterator<char>());
    TEST_ASSERT_NOT_EQUAL(std::string::npos, contents.find("600,V1,BEGIN"));
    TEST_ASSERT_NOT_EQUAL(std::string::npos, contents.find("700,V1,END"));
    log.resetForTest();
}

void test_stop_drains_queue_and_confirms_exit_before_storage_handoff() {
    fs::FS filesystem(root);
    StorageManager storage = makeStorage(filesystem);
    ProductEventLog log;
    TEST_ASSERT_TRUE(log.begin(30, storage));
    TEST_ASSERT_TRUE(log.enqueueForTest(endEvent(100)));
    TEST_ASSERT_TRUE(log.enqueueForTest(endEvent(200)));

    log.requestStopForTest(300);
    log.runWriterForTest();
    TEST_ASSERT_TRUE(log.writerStopped());
    TEST_ASSERT_TRUE(log.stopAndFlush(301, 0));
    TEST_ASSERT_EQUAL_UINT32(0, HealthCounters::eventShutdownFailures());

    StorageManager::SDLockTimed subsequentStorage(storage.getSDMutex(), 1);
    TEST_ASSERT_TRUE(subsequentStorage);
    const std::string contents = [&]() {
        std::ifstream input(root / "events" / "events_30.csv", std::ios::binary);
        return std::string(std::istreambuf_iterator<char>(input), std::istreambuf_iterator<char>());
    }();
    TEST_ASSERT_NOT_EQUAL(std::string::npos, contents.find("100,V1,END"));
    TEST_ASSERT_NOT_EQUAL(std::string::npos, contents.find("200,V1,END"));
    log.resetForTest();
}

void test_shutdown_close_failure_cannot_hold_product_availability() {
    fs::FS filesystem(root);
    StorageManager storage = makeStorage(filesystem);
    ProductEventLog log;
    TEST_ASSERT_TRUE(log.begin(31, storage));
    TEST_ASSERT_TRUE(log.enqueueForTest(endEvent(100)));
    TEST_ASSERT_TRUE(log.drainOneForTest());

    log.requestStopForTest(200);
    StorageManager::mockSdLockState.failNextBlockingLock = true;
    log.runWriterForTest();
    TEST_ASSERT_TRUE(log.writerStopped());
    TEST_ASSERT_TRUE(log.stopAndFlush(201, 0));
    TEST_ASSERT_TRUE(log.stopAndFlush(202, 0));
    TEST_ASSERT_EQUAL_UINT32(1, HealthCounters::eventShutdownFailures());
    log.resetForTest();
}

void test_aborted_shutdown_restarts_once_and_accepts_new_event() {
    fs::FS filesystem(root);
    StorageManager storage = makeStorage(filesystem);
    ProductEventLog log;
    TEST_ASSERT_TRUE(log.begin(32, storage));
    TEST_ASSERT_TRUE(log.enqueueForTest(endEvent(100)));
    log.requestStopForTest(200);
    log.runWriterForTest();
    TEST_ASSERT_TRUE(log.stopAndFlush(201, 0));

    TEST_ASSERT_TRUE(log.resumeAfterAbortedShutdown(0));
    TEST_ASSERT_TRUE(log.accepting());
    TEST_ASSERT_EQUAL_UINT32(2, g_mock_task_create_state.standardCalls);
    TEST_ASSERT_TRUE(log.resumeAfterAbortedShutdown(0));
    TEST_ASSERT_EQUAL_UINT32(2, g_mock_task_create_state.standardCalls);

    TEST_ASSERT_TRUE(log.enqueueForTest(endEvent(300)));
    log.requestStopForTest(400);
    log.runWriterForTest();
    TEST_ASSERT_TRUE(log.stopAndFlush(401, 0));

    std::ifstream input(root / "events" / "events_32.csv", std::ios::binary);
    const std::string contents((std::istreambuf_iterator<char>(input)), std::istreambuf_iterator<char>());
    TEST_ASSERT_NOT_EQUAL(std::string::npos, contents.find("100,V1,END"));
    TEST_ASSERT_NOT_EQUAL(std::string::npos, contents.find("300,V1,END"));
    log.resetForTest();
}

void test_resume_cancels_live_stop_without_duplicate_task() {
    fs::FS filesystem(root);
    StorageManager storage = makeStorage(filesystem);
    ProductEventLog log;
    TEST_ASSERT_TRUE(log.begin(33, storage));
    log.requestStopForTest(100);
    TEST_ASSERT_TRUE(log.resumeAfterAbortedShutdown(0));
    TEST_ASSERT_TRUE(log.accepting());
    TEST_ASSERT_EQUAL_UINT32(1, g_mock_task_create_state.standardCalls);
    TEST_ASSERT_EQUAL_UINT32(0, g_mock_task_notify_state.giveCalls);
    TEST_ASSERT_TRUE(log.resumeAfterAbortedShutdown(0));
    TEST_ASSERT_EQUAL_UINT32(1, g_mock_task_create_state.standardCalls);
    TEST_ASSERT_EQUAL_UINT32(0, g_mock_task_notify_state.giveCalls);
    log.resetForTest();
}

void test_shutdown_paths_never_notify_a_surrendered_writer() {
    fs::FS filesystem(root);
    StorageManager storage = makeStorage(filesystem);
    ProductEventLog log;
    TEST_ASSERT_TRUE(log.begin(34, storage));

    log.requestStopForTest(100);
    log.runWriterForTest();
    TEST_ASSERT_TRUE(log.writerStopped());
    TEST_ASSERT_TRUE(log.stopAndFlush(101, 0));
    TEST_ASSERT_TRUE(log.resumeAfterAbortedShutdown(0));
    TEST_ASSERT_FALSE(log.stopAndFlush(102, 0));
    TEST_ASSERT_EQUAL_UINT32(0, g_mock_task_notify_state.giveCalls);

    log.runWriterForTest();
    TEST_ASSERT_TRUE(log.writerStopped());
    log.resetForTest();
}

void runRetentionBoundary(int32_t finalDelta, bool expectWrite) {
    const ProductEvent event = multiRowEvent(500);
    const size_t headerBytes = sizeof(kProductEventSchemaHeader) - 1;
    const size_t eventBytes = serializedBytes(event);
    // Reach the runtime limit through writes, after boot has reserved space.
    const ProductEvent filler = endEvent(0);
    constexpr size_t fillerCount = 256;
    const size_t fillerBytes = fillerCount * serializedBytes(filler);
    const int64_t priorBytes = static_cast<int64_t>(ProductEventLog::kMaxTotalBytes - headerBytes -
                                                   fillerBytes - eventBytes) +
                               static_cast<int64_t>(finalDelta);
    TEST_ASSERT_GREATER_OR_EQUAL_INT64(0, priorBytes);
    writeSizedPriorFile(static_cast<size_t>(priorBytes));

    fs::FS filesystem(root);
    StorageManager storage = makeStorage(filesystem);
    ProductEventLog log;
    TEST_ASSERT_TRUE(log.begin(40, storage));
    TEST_ASSERT_TRUE(std::filesystem::exists(root / "events" / "events_1.csv"));
    for (size_t i = 0; i < fillerCount; ++i) {
        TEST_ASSERT_TRUE(log.enqueueForTest(filler));
        TEST_ASSERT_TRUE(log.drainOneForTest());
    }
    TEST_ASSERT_TRUE(log.enqueueForTest(event));
    TEST_ASSERT_EQUAL(expectWrite, log.drainOneForTest());

    const std::filesystem::path active = root / "events" / "events_40.csv";
    if (expectWrite) {
        TEST_ASSERT_TRUE(log.accepting());
        TEST_ASSERT_EQUAL_UINT32(0, HealthCounters::eventRetentionExhaustions());
    } else {
        TEST_ASSERT_FALSE(log.accepting());
        TEST_ASSERT_FALSE(log.enabled());
        TEST_ASSERT_EQUAL_UINT32(1, HealthCounters::eventRetentionExhaustions());
        TEST_ASSERT_EQUAL_UINT32(1, HealthCounters::eventDrops());
    }
    log.resetForTest();
    TEST_ASSERT_EQUAL_UINT64(headerBytes + fillerBytes + (expectWrite ? eventBytes : 0),
                             std::filesystem::file_size(active));
    TEST_ASSERT_LESS_OR_EQUAL_UINT64(ProductEventLog::kMaxTotalBytes, retainedFileBytes());
}

void test_runtime_retention_multirow_immediately_below_limit() { runRetentionBoundary(-1, true); }

void test_runtime_retention_multirow_exactly_at_limit() { runRetentionBoundary(0, true); }

void test_runtime_retention_multirow_above_limit_preserves_rows() { runRetentionBoundary(1, false); }

void test_naturally_exhausted_log_recovers_on_following_boots() {
    fs::FS filesystem(root);
    StorageManager storage = makeStorage(filesystem);
    ProductEventLog full;
    TEST_ASSERT_TRUE(full.begin(40, storage));
    const ProductEvent event = multiRowEvent(500);
    size_t written = 0;
    const size_t maxAttempts = ProductEventLog::kMaxTotalBytes / std::strlen(multiRowRecord) + 1;
    for (size_t i = 0; i < maxAttempts; ++i) {
        TEST_ASSERT_TRUE(full.enqueueForTest(event));
        if (!full.drainOneForTest()) break;
        ++written;
    }
    const bool exhausted = !full.accepting();
    full.resetForTest();
    TEST_ASSERT_TRUE(exhausted);
    TEST_ASSERT_GREATER_THAN_UINT32(0, written);
    std::string expected = kProductEventSchemaHeader;
    for (size_t i = 0; i < written; ++i) expected += multiRowRecord;
    const std::string contents = readEventFile(40);
    TEST_ASSERT_EQUAL_UINT64(expected.size(), contents.size());
    TEST_ASSERT_EQUAL_MEMORY(expected.data(), contents.data(), expected.size());
    TEST_ASSERT_LESS_OR_EQUAL_UINT64(ProductEventLog::kMaxTotalBytes, retainedFileBytes());

    for (uint32_t bootId = 41; bootId <= 43; ++bootId) {
        ProductEventLog recovered;
        TEST_ASSERT_TRUE(recovered.begin(bootId, storage));
        TEST_ASSERT_TRUE(recovered.enqueueForTest(event));
        const bool wrote = recovered.drainOneForTest();
        const bool accepting = recovered.accepting();
        recovered.resetForTest();
        TEST_ASSERT_TRUE(wrote);
        TEST_ASSERT_TRUE(accepting);
        const std::string record = std::string(kProductEventSchemaHeader) + multiRowRecord;
        TEST_ASSERT_EQUAL_STRING(record.c_str(), readEventFile(bootId).c_str());
        TEST_ASSERT_LESS_OR_EQUAL_UINT64(ProductEventLog::kMaxTotalBytes, retainedFileBytes());
    }
}

void test_boot_reclaims_space_for_full_table_and_pending_gap() {
    // A header alone fits, but there must also be room for the first complete
    // snapshot and a GAP if producers fill the queue before the writer runs.
    writeSizedPriorFile(ProductEventLog::kMaxTotalBytes - (sizeof(kProductEventSchemaHeader) - 1));
    fs::FS filesystem(root);
    StorageManager storage = makeStorage(filesystem);
    ProductEventLog log;
    TEST_ASSERT_TRUE(log.begin(40, storage));
    ProductEvent event = multiRowEvent(UINT32_MAX);
    event.id = UINT32_MAX;
    event.sequence = UINT32_MAX;
    event.data.v1.count = kProductEventMaxV1Alerts;
    for (auto& alert : event.data.v1.alerts) {
        alert = ProductV1Alert{34700, BAND_KA, DIR_FRONT, 8, 0, 1};
    }
    TEST_ASSERT_TRUE(log.enqueueForTest(event));
    for (size_t i = 1; i < ProductEventLog::kQueueCapacity; ++i) {
        TEST_ASSERT_TRUE(log.enqueueForTest(endEvent(600)));
    }
    TEST_ASSERT_FALSE(log.enqueueForTest(endEvent(999)));
    const bool wrote = log.drainOneForTest();
    log.resetForTest();
    TEST_ASSERT_TRUE(wrote);
    std::string expected = std::string(kProductEventSchemaHeader) +
        "999,SYS,GAP,0,1,0,1,lost=1;first_ms=999;last_ms=999\n";
    for (size_t i = 0; i < kProductEventMaxV1Alerts; ++i) {
        expected += "4294967295,V1,BEGIN,4294967295,4294967295," + std::to_string(i) +
            ",15,band=Ka;freq=34700;dir=F;front=8;rear=0;priority=1\n";
    }
    TEST_ASSERT_EQUAL_STRING(expected.c_str(), readEventFile(40).c_str());
    TEST_ASSERT_LESS_OR_EQUAL_UINT64(ProductEventLog::kMaxTotalBytes, retainedFileBytes());
}

void test_boot_retention_reclaims_oldest_files_until_records_fit() {
    writeSizedPriorFile(ProductEventLog::kMaxTotalBytes - 23 - 1024 - 4096, 20);
    writeSizedPriorFile(1024, 3);
    writeSizedPriorFile(4096, 11);
    const auto events = root / "events";
    std::ofstream(events / "notes.txt") << "keep\n";
    fs::FS filesystem(root);
    StorageManager storage = makeStorage(filesystem);
    ProductEventLog log;
    TEST_ASSERT_TRUE(log.begin(40, storage));
    TEST_ASSERT_FALSE(std::filesystem::exists(events / "events_3.csv"));
    TEST_ASSERT_FALSE(std::filesystem::exists(events / "events_11.csv"));
    TEST_ASSERT_TRUE(std::filesystem::exists(events / "events_20.csv"));
    TEST_ASSERT_TRUE(std::filesystem::exists(events / "notes.txt"));
    TEST_ASSERT_FALSE(std::filesystem::exists(events / "events_40.csv"));
    TEST_ASSERT_TRUE(log.enqueueForTest(multiRowEvent(500)));
    TEST_ASSERT_TRUE(log.drainOneForTest());
    log.resetForTest();
    const std::string expected = std::string(kProductEventSchemaHeader) + multiRowRecord;
    TEST_ASSERT_EQUAL_STRING(expected.c_str(), readEventFile(40).c_str());
    TEST_ASSERT_LESS_OR_EQUAL_UINT64(ProductEventLog::kMaxTotalBytes, retainedFileBytes());
}

void test_boot_retention_removal_failure_preserves_newer_files_when_seen_first() {
    writeSizedPriorFile(ProductEventLog::kMaxTotalBytes / 2, 20);
    writeSizedPriorFile(ProductEventLog::kMaxTotalBytes / 2, 3);
    fs::FS filesystem(root);
    // Force the adverse order while still reading real files and metadata.
    StorageDirectoryTest::lastEntry = "events_3.csv";
    {
        StorageDirectory order(filesystem, "/events");
        TEST_ASSERT_EQUAL_STRING("events_20.csv", order.next());
        TEST_ASSERT_EQUAL_STRING("events_3.csv", order.next());
        TEST_ASSERT_NULL(order.next());
        TEST_ASSERT_TRUE(order.complete());
    }
    fs::mock_fail_next_remove("/events/events_3.csv");
    StorageManager storage = makeStorage(filesystem);
    ProductEventLog log;
    TEST_ASSERT_FALSE(log.begin(40, storage));
    TEST_ASSERT_FALSE(log.accepting());
    TEST_ASSERT_FALSE(log.enabled());
    TEST_ASSERT_TRUE(std::filesystem::exists(root / "events" / "events_3.csv"));
    TEST_ASSERT_TRUE(std::filesystem::exists(root / "events" / "events_20.csv"));
    TEST_ASSERT_FALSE(std::filesystem::exists(root / "events" / "events_40.csv"));
    log.resetForTest();
}

void test_boot_retention_reserves_one_slot_for_the_lazy_active_file() {
    const std::filesystem::path events = root / "events";
    std::filesystem::create_directories(events);
    for (uint32_t bootId = 1; bootId <= ProductEventLog::kMaxFiles; ++bootId) {
        std::ofstream(events / ("events_" + std::to_string(bootId) + ".csv")) << "old\n";
    }

    fs::FS filesystem(root);
    StorageManager storage = makeStorage(filesystem);
    ProductEventLog log;
    TEST_ASSERT_TRUE(log.begin(21, storage));
    TEST_ASSERT_FALSE(std::filesystem::exists(events / "events_1.csv"));
    TEST_ASSERT_EQUAL_UINT32(ProductEventLog::kMaxFiles - 1,
                             static_cast<uint32_t>(std::distance(std::filesystem::directory_iterator(events),
                                                                 std::filesystem::directory_iterator{})));

    TEST_ASSERT_TRUE(log.enqueueForTest(endEvent(800)));
    TEST_ASSERT_TRUE(log.drainOneForTest());
    TEST_ASSERT_TRUE(std::filesystem::exists(events / "events_21.csv"));
    TEST_ASSERT_EQUAL_UINT32(ProductEventLog::kMaxFiles,
                             static_cast<uint32_t>(std::distance(std::filesystem::directory_iterator(events),
                                                                 std::filesystem::directory_iterator{})));
    log.resetForTest();
}


void test_child_open_failure_cannot_hide_retained_bytes() {
    writeSizedPriorFile(ProductEventLog::kMaxTotalBytes, 1);
    fs::mock_exists_uses_read_open(true);
    fs::mock_fail_next_directory_entry_open("events_1.csv");
    fs::FS filesystem(root);
    StorageManager storage = makeStorage(filesystem);
    ProductEventLog log;
    TEST_ASSERT_TRUE(log.begin(2, storage));
    TEST_ASSERT_TRUE(log.enqueueForTest(endEvent(100)));
    TEST_ASSERT_TRUE(log.drainOneForTest());
    log.resetForTest();
    TEST_ASSERT_LESS_OR_EQUAL_UINT64(ProductEventLog::kMaxTotalBytes, retainedFileBytes());
    TEST_ASSERT_FALSE(std::filesystem::exists(root / "events/events_1.csv"));
}

void test_incomplete_retention_scan_closes_admission_then_next_boot_recovers() {
    for (size_t failAfter : {0u, 1u}) {
        setUp();
        writeSizedPriorFile(ProductEventLog::kMaxTotalBytes / 2, 1);
        writeSizedPriorFile(ProductEventLog::kMaxTotalBytes / 2, 2);
        fs::FS filesystem(root);
        StorageManager storage = makeStorage(filesystem);
        StorageDirectoryTest::failRead(failAfter);
        ProductEventLog log;
        TEST_ASSERT_FALSE(log.begin(3, storage));
        TEST_ASSERT_FALSE(log.enabled());
        TEST_ASSERT_FALSE(log.accepting());
        TEST_ASSERT_FALSE(log.enqueueForTest(endEvent(100)));
        TEST_ASSERT_EQUAL_UINT64(ProductEventLog::kMaxTotalBytes, retainedFileBytes());
        log.resetForTest();
        StorageDirectoryTest::reset();
        TEST_ASSERT_TRUE(log.begin(4, storage));
        TEST_ASSERT_TRUE(log.enqueueForTest(multiRowEvent(500)));
        TEST_ASSERT_TRUE(log.drainOneForTest());
        log.resetForTest();
        TEST_ASSERT_LESS_OR_EQUAL_UINT64(ProductEventLog::kMaxTotalBytes, retainedFileBytes());
        TEST_ASSERT_NOT_EQUAL(std::string::npos, readEventFile(4).find(multiRowRecord));
    }
}

void test_late_retention_scan_failure_preserves_all_existing_files() {
    const auto events = root / "events";
    std::filesystem::create_directories(events);
    std::string before[ProductEventLog::kMaxFiles];
    for (uint32_t bootId = 1; bootId <= ProductEventLog::kMaxFiles; ++bootId) {
        char row[256];
        const size_t length = serializeProductEventRow(endEvent(bootId * 100), 0, row, sizeof(row));
        TEST_ASSERT_GREATER_THAN_UINT64(0, length);
        before[bootId - 1] = std::string(kProductEventSchemaHeader) + std::string(row, length);
        std::ofstream(events / ("events_" + std::to_string(bootId) + ".csv"), std::ios::binary)
            << before[bootId - 1];
    }

    fs::FS filesystem(root);
    StorageManager storage = makeStorage(filesystem);
    StorageDirectoryTest::failRead(ProductEventLog::kMaxFiles);
    ProductEventLog log;
    const bool began = log.begin(ProductEventLog::kMaxFiles + 1, storage);
    const bool enabled = log.enabled();
    const bool accepting = log.accepting();
    bool present[ProductEventLog::kMaxFiles]{};
    std::string after[ProductEventLog::kMaxFiles];
    for (uint32_t bootId = 1; bootId <= ProductEventLog::kMaxFiles; ++bootId) {
        present[bootId - 1] = std::filesystem::exists(events / ("events_" + std::to_string(bootId) + ".csv"));
        after[bootId - 1] = readEventFile(bootId);
    }
    const size_t fileCount = static_cast<size_t>(std::distance(std::filesystem::directory_iterator(events),
                                                              std::filesystem::directory_iterator{}));
    // Release mock writer/queue ownership before any assertion can leave this test.
    log.resetForTest();
    StorageDirectoryTest::reset();

    TEST_ASSERT_FALSE(began);
    TEST_ASSERT_FALSE(enabled);
    TEST_ASSERT_FALSE(accepting);
    TEST_ASSERT_EQUAL_UINT32(ProductEventLog::kMaxFiles, fileCount);
    for (uint32_t bootId = 1; bootId <= ProductEventLog::kMaxFiles; ++bootId) {
        const std::string path = "events_" + std::to_string(bootId) + ".csv";
        TEST_ASSERT_TRUE_MESSAGE(present[bootId - 1], path.c_str());
        TEST_ASSERT_EQUAL_STRING_MESSAGE(before[bootId - 1].c_str(), after[bootId - 1].c_str(), path.c_str());
    }

    const bool recovered = log.begin(ProductEventLog::kMaxFiles + 2, storage);
    const size_t retainedCount = static_cast<size_t>(std::distance(std::filesystem::directory_iterator(events),
                                                                  std::filesystem::directory_iterator{}));
    const bool oldestRemoved = !std::filesystem::exists(events / "events_1.csv");
    const bool queued = recovered && log.enqueueForTest(endEvent(3000));
    const bool wrote = queued && log.drainOneForTest();
    const size_t countAfterWrite = static_cast<size_t>(std::distance(std::filesystem::directory_iterator(events),
                                                                    std::filesystem::directory_iterator{}));
    log.resetForTest();
    TEST_ASSERT_TRUE(recovered);
    TEST_ASSERT_EQUAL_UINT32(ProductEventLog::kMaxFiles - 1, retainedCount);
    TEST_ASSERT_TRUE(oldestRemoved);
    TEST_ASSERT_TRUE(wrote);
    TEST_ASSERT_EQUAL_UINT32(ProductEventLog::kMaxFiles, countAfterWrite);
    for (uint32_t bootId = 2; bootId <= ProductEventLog::kMaxFiles; ++bootId) {
        TEST_ASSERT_EQUAL_STRING(before[bootId - 1].c_str(), readEventFile(bootId).c_str());
    }
}

void test_late_retention_metadata_failure_preserves_existing_files() {
    const auto events = root / "events";
    std::filesystem::create_directories(events);
    for (uint32_t bootId = 1; bootId <= ProductEventLog::kMaxFiles + 1; ++bootId) {
        std::ofstream(events / ("events_" + std::to_string(bootId) + ".csv")) << "old=" << bootId << '\n';
    }
    fs::FS filesystem(root);
    // Make the last actual directory entry unreadable, rather than assuming
    // that creation order or a particular spelling determines readdir order.
    std::string unavailable;
    {
        StorageDirectory order(filesystem, "/events");
        while (const char* name = order.next()) unavailable = name;
        TEST_ASSERT_TRUE(order.complete());
    }
    TEST_ASSERT_FALSE(unavailable.empty());
    std::filesystem::remove(events / unavailable);
    std::filesystem::create_symlink("missing-target", events / unavailable);
    size_t beforeUnavailable = 0;
    {
        StorageDirectory order(filesystem, "/events");
        while (const char* name = order.next()) {
            if (unavailable == name) break;
            ++beforeUnavailable;
        }
    }
    TEST_ASSERT_EQUAL_UINT32(ProductEventLog::kMaxFiles, beforeUnavailable);
    StorageManager storage = makeStorage(filesystem);
    ProductEventLog log;
    const bool began = log.begin(40, storage);
    const bool enabled = log.enabled();
    const bool accepting = log.accepting();
    log.resetForTest();
    TEST_ASSERT_FALSE(began);
    TEST_ASSERT_FALSE(enabled);
    TEST_ASSERT_FALSE(accepting);
    TEST_ASSERT_TRUE(std::filesystem::is_symlink(events / unavailable));
    for (uint32_t bootId = 1; bootId <= ProductEventLog::kMaxFiles + 1; ++bootId) {
        if (unavailable == "events_" + std::to_string(bootId) + ".csv") continue;
        const std::string expected = "old=" + std::to_string(bootId) + "\n";
        TEST_ASSERT_EQUAL_STRING(expected.c_str(), readEventFile(bootId).c_str());
    }
}

void test_retention_deletion_pass_failure_keeps_newest_files() {
    for (unsigned failure = 0; failure < 3; ++failure) {
        setUp();
        const auto events = root / "events";
        std::filesystem::create_directories(events);
        for (uint32_t bootId = 1; bootId <= ProductEventLog::kMaxFiles; ++bootId) {
            std::ofstream(events / ("events_" + std::to_string(bootId) + ".csv")) << "old=" << bootId << '\n';
        }
        fs::FS filesystem(root);
        StorageManager storage = makeStorage(filesystem);
        if (failure < 2) StorageDirectoryTest::failRead(failure == 0 ? 0 : ProductEventLog::kMaxFiles, 2);
        else fs::mock_fail_next_remove("/events/events_1.csv");
        ProductEventLog log;
        const bool began = log.begin(40, storage);
        const bool enabled = log.enabled();
        const bool accepting = log.accepting();
        log.resetForTest();
        StorageDirectoryTest::reset();
        TEST_ASSERT_FALSE(began);
        TEST_ASSERT_FALSE(enabled);
        TEST_ASSERT_FALSE(accepting);
        TEST_ASSERT_FALSE(std::filesystem::exists(events / "events_40.csv"));
        // A late deletion-pass error may follow an already-approved old-file
        // removal. It must never remove a retained newer file or admit writes.
        if (failure == 1) TEST_ASSERT_FALSE(std::filesystem::exists(events / "events_1.csv"));
        else TEST_ASSERT_EQUAL_STRING("old=1\n", readEventFile(1).c_str());
        for (uint32_t bootId = 2; bootId <= ProductEventLog::kMaxFiles; ++bootId) {
            const std::string expected = "old=" + std::to_string(bootId) + "\n";
            TEST_ASSERT_EQUAL_STRING(expected.c_str(), readEventFile(bootId).c_str());
        }
    }
}

void test_retention_keeps_exact_paths_for_duplicate_boot_id_spellings() {
    const auto events = root / "events";
    std::filesystem::create_directories(events);
    std::ofstream(events / "events_1.csv") << "plain\n";
    std::ofstream(events / "events_01.csv") << "leading-zero\n";
    for (uint32_t bootId = 2; bootId < ProductEventLog::kMaxFiles; ++bootId) {
        std::ofstream(events / ("events_" + std::to_string(bootId) + ".csv")) << "old=" << bootId << '\n';
    }
    fs::FS filesystem(root);
    StorageManager storage = makeStorage(filesystem);
    ProductEventLog log;
    const bool began = log.begin(40, storage);
    const size_t retainedCount = static_cast<size_t>(std::distance(std::filesystem::directory_iterator(events),
                                                                  std::filesystem::directory_iterator{}));
    const bool plain = std::filesystem::exists(events / "events_1.csv");
    const bool leadingZero = std::filesystem::exists(events / "events_01.csv");
    log.resetForTest();
    TEST_ASSERT_TRUE(began);
    TEST_ASSERT_EQUAL_UINT32(ProductEventLog::kMaxFiles - 1, retainedCount);
    TEST_ASSERT_NOT_EQUAL(plain, leadingZero);
    if (plain) TEST_ASSERT_EQUAL_STRING("plain\n", readEventFile(1).c_str());
    if (leadingZero) {
        std::ifstream input(events / "events_01.csv");
        const std::string contents((std::istreambuf_iterator<char>(input)), std::istreambuf_iterator<char>());
        TEST_ASSERT_EQUAL_STRING("leading-zero\n", contents.c_str());
    }
    for (uint32_t bootId = 2; bootId < ProductEventLog::kMaxFiles; ++bootId) {
        const std::string expected = "old=" + std::to_string(bootId) + "\n";
        TEST_ASSERT_EQUAL_STRING(expected.c_str(), readEventFile(bootId).c_str());
    }
}

void test_directory_open_failure_cannot_be_treated_as_no_retained_files() {
    std::ofstream(root / "events") << "unavailable directory";
    fs::FS filesystem(root);
    StorageManager storage = makeStorage(filesystem);
    ProductEventLog log;
    TEST_ASSERT_FALSE(log.begin(2, storage));
    TEST_ASSERT_FALSE(log.accepting());
    TEST_ASSERT_FALSE(log.enqueueForTest(endEvent(100)));
    log.resetForTest();
}

void test_unreadable_retained_metadata_blocks_writes_until_recovery() {
    writeSizedPriorFile(1024, 1);
    // A directory entry whose target vanished models enumeration succeeding
    // while stat cannot establish a size; it must not count as an empty file.
    std::filesystem::create_symlink("missing-target", root / "events/events_2.csv");
    fs::FS filesystem(root);
    StorageManager storage = makeStorage(filesystem);
    ProductEventLog log;
    TEST_ASSERT_FALSE(log.begin(3, storage));
    TEST_ASSERT_FALSE(log.accepting());
    TEST_ASSERT_FALSE(log.enqueueForTest(endEvent(100)));
    log.resetForTest();
    std::filesystem::remove(root / "events/events_2.csv");
    TEST_ASSERT_TRUE(log.begin(4, storage));
    TEST_ASSERT_TRUE(log.enqueueForTest(endEvent(200)));
    TEST_ASSERT_TRUE(log.drainOneForTest());
    log.resetForTest();
    TEST_ASSERT_NOT_EQUAL(std::string::npos, readEventFile(4).find("200,V1,END"));
    TEST_ASSERT_LESS_OR_EQUAL_UINT64(ProductEventLog::kMaxTotalBytes, retainedFileBytes());
}

void test_resume_read_open_failure_cannot_truncate_existing_event_file() {
    fs::FS filesystem(root);
    StorageManager storage = makeStorage(filesystem);
    ProductEventLog log;
    TEST_ASSERT_TRUE(log.begin(2, storage));
    TEST_ASSERT_TRUE(log.enqueueForTest(endEvent(100)));
    TEST_ASSERT_TRUE(log.drainOneForTest());
    log.requestStopForTest(150);
    log.runWriterForTest();
    const std::string before = readEventFile(2);
    TEST_ASSERT_TRUE(log.writerStopped());
    fs::mock_exists_uses_read_open(true);
    fs::mock_fail_next_read_open("/events/events_2.csv");
    TEST_ASSERT_TRUE(log.resumeAfterAbortedShutdown(0));
    TEST_ASSERT_TRUE(log.enqueueForTest(endEvent(200)));
    TEST_ASSERT_TRUE(log.drainOneForTest());
    log.resetForTest();
    const std::string after = readEventFile(2);
    TEST_ASSERT_EQUAL_STRING(before.c_str(), after.substr(0, before.size()).c_str());
    TEST_ASSERT_NOT_EQUAL(std::string::npos, after.find("200,V1,END"));
}

void test_failed_maintenance_exit_keeps_health_open_and_resumes_writing_before_retry() {
    fs::FS filesystem(root);
    StorageManager storage = makeStorage(filesystem);
    struct Exit {
        ProductEventLog log;
        HealthJournal health;
        bool saved = false;
        unsigned restarts = 0;
    } exit;
    TEST_ASSERT_TRUE(exit.log.begin(41, storage));
    TEST_ASSERT_TRUE(exit.health.begin(storage, 41, "img", "SW", ShutdownEvidence::Unknown, false));
    WifiSystemApiService::RebootRuntime runtime;
    runtime.maintenanceBootActive = true;
    runtime.ctx = &exit;
    runtime.prepareCleanRestart = [](void* ctx) {
        auto& log = static_cast<Exit*>(ctx)->log;
        // Execute the real stopped-writer handoff deterministically on the host.
        log.requestStopForTest(100);
        log.runWriterTaskForTest();
        return log.stopAndFlush(100, 0);
    };
    runtime.persistSettings = [](bool, void* ctx) {
        auto& state = *static_cast<Exit*>(ctx);
        if (state.saved) state.health.end(200);
        return state.saved;
    };
    runtime.resumeAfterFailedSave = [](void* ctx) {
        return static_cast<Exit*>(ctx)->log.resumeAfterAbortedShutdown(0);
    };
    runtime.restart = [](void* ctx) { ++static_cast<Exit*>(ctx)->restarts; };
    WebServer server(80);
    WifiSystemApiService::handleApiRebootNormal(server, runtime);
    TEST_ASSERT_EQUAL_INT(500, server.lastStatusCode);
    TEST_ASSERT_TRUE(exit.log.accepting());
    std::ifstream first(root / "health.log");
    const std::string before((std::istreambuf_iterator<char>(first)), std::istreambuf_iterator<char>());
    TEST_ASSERT_EQUAL(std::string::npos, before.find("END,"));
    const auto activity = AlertData::create(BAND_KA, DIR_FRONT, 5, 0, 34700);
    exit.log.observeV1Table(&activity, 1, 0, 150);
    exit.saved = true;
    WifiSystemApiService::handleApiRebootNormal(server, runtime);
    TEST_ASSERT_EQUAL_INT(202, server.lastStatusCode);
    TEST_ASSERT_EQUAL_UINT(1, exit.restarts);
    TEST_ASSERT_NOT_EQUAL(std::string::npos, readEventFile(41).find("150,V1,BEGIN"));
    std::ifstream second(root / "health.log");
    const std::string after((std::istreambuf_iterator<char>(second)), std::istreambuf_iterator<char>());
    TEST_ASSERT_NOT_EQUAL(std::string::npos, after.find("END,boot=41,ms=200,result=CLEAN"));
    TEST_ASSERT_EQUAL(after.find("END,"), after.rfind("END,"));
    exit.log.resetForTest();
}

int main() {
    UNITY_BEGIN();
    RUN_TEST(test_sd_locks_use_the_requested_timeout_and_release_only_once);
    RUN_TEST(test_failed_maintenance_exit_keeps_health_open_and_resumes_writing_before_retry);
    RUN_TEST(test_child_open_failure_cannot_hide_retained_bytes);
    RUN_TEST(test_incomplete_retention_scan_closes_admission_then_next_boot_recovers);
    RUN_TEST(test_late_retention_scan_failure_preserves_all_existing_files);
    RUN_TEST(test_late_retention_metadata_failure_preserves_existing_files);
    RUN_TEST(test_retention_deletion_pass_failure_keeps_newest_files);
    RUN_TEST(test_retention_keeps_exact_paths_for_duplicate_boot_id_spellings);
    RUN_TEST(test_directory_open_failure_cannot_be_treated_as_no_retained_files);
    RUN_TEST(test_unreadable_retained_metadata_blocks_writes_until_recovery);
    RUN_TEST(test_resume_read_open_failure_cannot_truncate_existing_event_file);
    RUN_TEST(test_start_creates_one_self_owned_writer);
    RUN_TEST(test_queue_is_single_static_bounded_and_full_coalesces_gap);
    RUN_TEST(test_gap_preserves_zero_timestamp_at_clock_wrap);
    RUN_TEST(test_concurrent_queue_drops_keep_count_and_time_range_together);
    RUN_TEST(test_event_file_is_lazy_and_uses_exact_combined_schema);
    RUN_TEST(test_first_write_failure_disables_writer_without_retry);
    RUN_TEST(test_stop_before_begin_is_successful_and_idempotent);
    RUN_TEST(test_storage_and_initialization_failures_are_already_stopped);
    RUN_TEST(test_runtime_writer_failure_releases_product_shutdown);
    RUN_TEST(test_live_writer_timeout_closes_admission_and_later_releases);
    RUN_TEST(test_concurrent_stop_flush_publishes_file_before_confirmation);
    RUN_TEST(test_boot_retention_reserves_one_slot_for_the_lazy_active_file);
    RUN_TEST(test_stop_drains_queue_and_confirms_exit_before_storage_handoff);
    RUN_TEST(test_shutdown_close_failure_cannot_hold_product_availability);
    RUN_TEST(test_aborted_shutdown_restarts_once_and_accepts_new_event);
    RUN_TEST(test_resume_cancels_live_stop_without_duplicate_task);
    RUN_TEST(test_shutdown_paths_never_notify_a_surrendered_writer);
    RUN_TEST(test_runtime_retention_multirow_immediately_below_limit);
    RUN_TEST(test_runtime_retention_multirow_exactly_at_limit);
    RUN_TEST(test_runtime_retention_multirow_above_limit_preserves_rows);
    RUN_TEST(test_naturally_exhausted_log_recovers_on_following_boots);
    RUN_TEST(test_boot_reclaims_space_for_full_table_and_pending_gap);
    RUN_TEST(test_boot_retention_reclaims_oldest_files_until_records_fit);
    RUN_TEST(test_boot_retention_removal_failure_preserves_newer_files_when_seen_first);
    return UNITY_END();
}
