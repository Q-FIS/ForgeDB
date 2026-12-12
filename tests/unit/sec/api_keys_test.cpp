
#include "../../../src/sec/api_keys.hpp"

#include <gtest/gtest.h>

#include <filesystem>
#include <fstream>
#include <string>
#include <chrono>
#include <atomic>
#include <thread>
#include <vector>

namespace {

class ApiKeysTest : public ::testing::Test {
protected:
    std::filesystem::path file;

    void SetUp() override {
        auto id = std::chrono::steady_clock::now()
                      .time_since_epoch().count();

        file = std::filesystem::temp_directory_path() /
               ("forge_api_keys_" + std::to_string(id) + ".txt");
    }

    void TearDown() override {
        std::error_code ec;
        std::filesystem::remove(file, ec);
    }

    void write_file(const std::string& content) {
        std::ofstream out(file);
        ASSERT_TRUE(out.is_open());
        out << content;
        out.close();
        ASSERT_TRUE(out.good());
    }
};

TEST_F(ApiKeysTest, LoadsKeysSuccessfully) {
    write_file("key-one\nkey-two\n");

    forge::sec::ApiKeyStore store;

    ASSERT_TRUE(store.load(file.string()));
    EXPECT_TRUE(store.contains("key-one"));
    EXPECT_TRUE(store.contains("key-two"));
    EXPECT_FALSE(store.contains("wrong-key"));
}

TEST_F(ApiKeysTest, IgnoresCommentsAndBlankLines) {
    write_file(
        "# This is a comment\n"
        "\n"
        "key-one\n"
        "   \n"
        "  # Another comment\n"
        "key-two\n"
    );

    forge::sec::ApiKeyStore store;

    ASSERT_TRUE(store.load(file.string()));

    EXPECT_TRUE(store.contains("key-one"));
    EXPECT_TRUE(store.contains("key-two"));
    EXPECT_FALSE(store.contains("# This is a comment"));
}

TEST_F(ApiKeysTest, TrimsSurroundingWhitespace) {
    write_file("  key-one  \n\tkey-two\t\n");

    forge::sec::ApiKeyStore store;

    ASSERT_TRUE(store.load(file.string()));

    EXPECT_TRUE(store.contains("key-one"));
    EXPECT_TRUE(store.contains("key-two"));
}

TEST_F(ApiKeysTest, ReplacesOldKeysOnReload) {
    write_file("old-key\n");

    forge::sec::ApiKeyStore store;
    ASSERT_TRUE(store.load(file.string()));
    ASSERT_TRUE(store.contains("old-key"));

    write_file("new-key\n");
    ASSERT_TRUE(store.load(file.string()));

    EXPECT_FALSE(store.contains("old-key"));
    EXPECT_TRUE(store.contains("new-key"));
}

TEST_F(ApiKeysTest, PreservesOldKeysIfFileCannotBeOpened) {
    write_file("valid-key\n");

    forge::sec::ApiKeyStore store;
    ASSERT_TRUE(store.load(file.string()));

    auto missing_file = file.string() + ".missing";
    EXPECT_FALSE(store.load(missing_file));

    EXPECT_TRUE(store.contains("valid-key"));
}

TEST_F(ApiKeysTest, HandlesDuplicateKeys) {
    write_file("same-key\nsame-key\n");

    forge::sec::ApiKeyStore store;

    ASSERT_TRUE(store.load(file.string()));
    EXPECT_TRUE(store.contains("same-key"));
}

TEST_F(ApiKeysTest, EmptyFileLoadsSuccessfully) {
    write_file("");

    forge::sec::ApiKeyStore store;

    EXPECT_TRUE(store.load(file.string()));
    EXPECT_FALSE(store.contains("any-key"));
}

TEST_F(ApiKeysTest, SupportsConcurrentLookupsAndReloads) {
    write_file("key-one\n");

    forge::sec::ApiKeyStore store;
    ASSERT_TRUE(store.load(file.string()));

    std::atomic<bool> start{false};
    std::vector<std::thread> workers;

    for (int i = 0; i < 4; ++i) {
        workers.emplace_back([&]() {
            while (!start.load()) {
                std::this_thread::yield();
            }

            for (int j = 0; j < 5000; ++j) {
                store.contains("key-one");
                store.contains("key-two");
            }
        });
    }

    start.store(true);

    bool reloads_succeeded = true;

    for (int i = 0; i < 50; ++i) {
        write_file(i % 2 == 0 ? "key-two\n" : "key-one\n");

        if (!store.load(file.string())) {
            reloads_succeeded = false;
        }
    }

    for (auto& worker : workers) {
        worker.join();
    }

    EXPECT_TRUE(reloads_succeeded);
    EXPECT_TRUE(store.contains("key-one"));
}

} // namespace
