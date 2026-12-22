/**
 * test_wifi_static_path_guard.cpp
 *
 * Pure-logic tests for the maintenance file server's dependency-free path
 * safety and served-path allowlist.
 */

#include <unity.h>

#include "../../src/modules/wifi/wifi_static_path_guard.cpp"

void setUp() {}
void tearDown() {}

void test_safe_path_rejects_null_empty_and_relative_inputs() {
    TEST_ASSERT_FALSE(WifiStaticPathGuard::isSafe(nullptr));
    TEST_ASSERT_FALSE(WifiStaticPathGuard::isSafe(""));
    TEST_ASSERT_FALSE(WifiStaticPathGuard::isSafe("index.html"));
}

void test_safe_path_rejects_whole_dot_dot_segments() {
    TEST_ASSERT_FALSE(WifiStaticPathGuard::isSafe("/../index.html"));
    TEST_ASSERT_FALSE(WifiStaticPathGuard::isSafe("/audio/../index.html"));
    TEST_ASSERT_FALSE(WifiStaticPathGuard::isSafe("/audio/.."));
}

void test_safe_path_allows_dot_dot_substrings() {
    TEST_ASSERT_TRUE(WifiStaticPathGuard::isSafe("/a..b"));
}

void test_safe_path_rejects_backslashes_anywhere() {
    TEST_ASSERT_FALSE(WifiStaticPathGuard::isSafe("/audio\\x.mul"));
    TEST_ASSERT_FALSE(WifiStaticPathGuard::isSafe("/audio/x.mul\\"));
}

void test_html_allowlist_accepts_every_page_path() {
    static constexpr const char* pages[][2] = {
        {"/", "/index.html"}, {"/alp", "/alp.html"}, {"/audio", "/audio.html"},
        {"/autopush", "/autopush.html"}, {"/colors", "/colors.html"}, {"/devices", "/devices.html"},
        {"/gps", "/gps.html"}, {"/obd", "/obd.html"}, {"/profiles", "/profiles.html"},
        {"/settings", "/settings.html"}, {"/first-use", "/first-use.html"},
    };
    for (const auto& page : pages) {
        for (const char* path : page) {
            const auto file = WifiStaticPathGuard::resolve(path);
            TEST_ASSERT_TRUE_MESSAGE(file.has_value(), path);
            TEST_ASSERT_EQUAL_STRING(page[1], file->path);
            TEST_ASSERT_EQUAL_STRING("text/html", file->contentType);
            TEST_ASSERT_FALSE(file->audio);
        }
    }
}

void test_first_use_page_does_not_open_other_paths() {
    TEST_ASSERT_FALSE(WifiStaticPathGuard::resolve("/dev").has_value());
    TEST_ASSERT_FALSE(WifiStaticPathGuard::resolve("/dev.html").has_value());
    TEST_ASSERT_FALSE(WifiStaticPathGuard::resolve("/undeclared.html").has_value());
    TEST_ASSERT_FALSE(WifiStaticPathGuard::resolve("/first-use/settings.json").has_value());
    TEST_ASSERT_FALSE(WifiStaticPathGuard::resolve("/first-use.json").has_value());
    TEST_ASSERT_FALSE(WifiStaticPathGuard::resolve("/first-use.html.bak").has_value());
    TEST_ASSERT_FALSE(WifiStaticPathGuard::resolve("/first-use/../settings.json").has_value());
}

void test_app_assets_are_served() {
    const char* paths[][2] = {
        {"/_app/env.js", "application/javascript"}, {"/_app/version.json", "application/json"},
        {"/_app/immutable/chunks/app.js", "application/javascript"}, {"/_app/immutable/app.css", "text/css"},
        {"/_app/immutable/font.woff2", "application/octet-stream"}
    };
    for (const auto& path : paths) {
        const auto file = WifiStaticPathGuard::resolve(path[0]);
        TEST_ASSERT_TRUE_MESSAGE(file.has_value(), path[0]);
        TEST_ASSERT_EQUAL_STRING(path[0], file->path);
        TEST_ASSERT_EQUAL_STRING(path[1], file->contentType);
        TEST_ASSERT_FALSE(file->audio);
    }
}

void test_single_file_audio_and_branding_assets_are_served() {
    const auto audio = WifiStaticPathGuard::resolve("/audio/x.mul");
    TEST_ASSERT_TRUE(audio.has_value() && audio->audio);
    TEST_ASSERT_EQUAL_STRING("application/octet-stream", audio->contentType);
    const auto image = WifiStaticPathGuard::resolve("/branding/x.png");
    TEST_ASSERT_TRUE(image.has_value() && !image->audio);
    TEST_ASSERT_EQUAL_STRING("image/png", image->contentType);
}

void test_single_file_assets_reject_nested_paths_and_wrong_suffixes() {
    TEST_ASSERT_FALSE(WifiStaticPathGuard::resolve("/audio/sub/x.mul").has_value());
    TEST_ASSERT_FALSE(WifiStaticPathGuard::resolve("/branding/sub/x.png").has_value());
    TEST_ASSERT_FALSE(WifiStaticPathGuard::resolve("/audio/x.png").has_value());
    TEST_ASSERT_FALSE(WifiStaticPathGuard::resolve("/branding/x.jpg").has_value());
}

int main() {
    UNITY_BEGIN();
    RUN_TEST(test_safe_path_rejects_null_empty_and_relative_inputs);
    RUN_TEST(test_safe_path_rejects_whole_dot_dot_segments);
    RUN_TEST(test_safe_path_allows_dot_dot_substrings);
    RUN_TEST(test_safe_path_rejects_backslashes_anywhere);
    RUN_TEST(test_html_allowlist_accepts_every_page_path);
    RUN_TEST(test_first_use_page_does_not_open_other_paths);
    RUN_TEST(test_app_assets_are_served);
    RUN_TEST(test_single_file_audio_and_branding_assets_are_served);
    RUN_TEST(test_single_file_assets_reject_nested_paths_and_wrong_suffixes);
    return UNITY_END();
}
