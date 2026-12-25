#include <unity.h>

#include "../mocks/WebServer.h"
#include "../../src/modules/wifi/wifi_system_api_service.cpp"

namespace {

struct Probe {
    bool accepting = true;
    int ends = 0;
    int persistCalls = 0;
    bool sdAvailable = false;
    int prepareCalls = 0;
    int restartCalls = 0;
    bool prepareResult = true;
    bool persistResult = true;
};

bool persist(bool sdAvailable, void* context) {
    auto* probe = static_cast<Probe*>(context);
    ++probe->persistCalls;
    probe->sdAvailable = sdAvailable;
    if (sdAvailable && probe->persistResult) ++probe->ends;
    return probe->persistResult;
}

bool prepare(void* context) {
    auto* probe = static_cast<Probe*>(context);
    ++probe->prepareCalls;
    if (probe->prepareResult) probe->accepting = false;
    return probe->prepareResult;
}

void restart(void* context) { ++static_cast<Probe*>(context)->restartCalls; }

WifiSystemApiService::RebootRuntime runtimeFor(Probe& probe) {
    WifiSystemApiService::RebootRuntime runtime;
    runtime.maintenanceBootActive = true;
    runtime.persistSettings = persist;
    runtime.prepareCleanRestart = prepare;
    runtime.resumeAfterFailedSave = [](void* ctx) {
        static_cast<Probe*>(ctx)->accepting = true;
        return true;
    };
    runtime.restart = restart;
    runtime.ctx = &probe;
    return runtime;
}

} // namespace

void setUp() {}
void tearDown() {}

void test_failed_writer_cleanup_saves_without_sd_and_still_restarts() {
    WebServer server(80);
    Probe probe;
    probe.prepareResult = false;

    WifiSystemApiService::handleApiRebootNormal(server, runtimeFor(probe));

    TEST_ASSERT_EQUAL_INT(202, server.lastStatusCode);
    TEST_ASSERT_EQUAL_STRING("{\"success\":true,\"rebooting\":true,\"target\":\"normal\"}",
                             server.lastBody.c_str());
    TEST_ASSERT_EQUAL_INT(1, probe.persistCalls);
    TEST_ASSERT_FALSE(probe.sdAvailable);
    TEST_ASSERT_EQUAL_INT(0, probe.ends);
    TEST_ASSERT_EQUAL_INT(1, probe.prepareCalls);
    TEST_ASSERT_EQUAL_INT(1, probe.restartCalls);
}

void test_failed_save_without_sd_is_reported_instead_of_restarting() {
    WebServer server(80);
    Probe probe;
    probe.prepareResult = false;
    probe.persistResult = false;

    WifiSystemApiService::handleApiRebootNormal(server, runtimeFor(probe));

    TEST_ASSERT_EQUAL_INT(500, server.lastStatusCode);
    TEST_ASSERT_EQUAL_INT(0, probe.restartCalls);
}

void test_confirmed_writer_shutdown_allows_restart() {
    WebServer server(80);
    Probe probe;

    WifiSystemApiService::handleApiRebootNormal(server, runtimeFor(probe));

    TEST_ASSERT_EQUAL_INT(202, server.lastStatusCode);
    TEST_ASSERT_EQUAL_INT(1, probe.persistCalls);
    TEST_ASSERT_TRUE(probe.sdAvailable);
    TEST_ASSERT_EQUAL_INT(1, probe.prepareCalls);
    TEST_ASSERT_EQUAL_INT(1, probe.restartCalls);
}

void test_failed_settings_persist_reports_failure_and_does_not_restart() {
    WebServer server(80);
    Probe probe;
    probe.persistResult = false;

    WifiSystemApiService::handleApiRebootNormal(server, runtimeFor(probe));

    TEST_ASSERT_EQUAL_INT(500, server.lastStatusCode);
    TEST_ASSERT_EQUAL_INT(1, probe.persistCalls);
    TEST_ASSERT_EQUAL_INT(1, probe.prepareCalls);
    TEST_ASSERT_EQUAL_INT(0, probe.restartCalls);
    TEST_ASSERT_TRUE(probe.accepting);
    TEST_ASSERT_EQUAL_INT(0, probe.ends);
    probe.persistResult = true;
    WifiSystemApiService::handleApiRebootNormal(server, runtimeFor(probe));
    TEST_ASSERT_EQUAL_INT(202, server.lastStatusCode);
    TEST_ASSERT_EQUAL_INT(1, probe.ends);
    TEST_ASSERT_EQUAL_INT(1, probe.restartCalls);
}

int main() {
    UNITY_BEGIN();
    RUN_TEST(test_failed_writer_cleanup_saves_without_sd_and_still_restarts);
    RUN_TEST(test_failed_save_without_sd_is_reported_instead_of_restarting);
    RUN_TEST(test_confirmed_writer_shutdown_allows_restart);
    RUN_TEST(test_failed_settings_persist_reports_failure_and_does_not_restart);
    return UNITY_END();
}
