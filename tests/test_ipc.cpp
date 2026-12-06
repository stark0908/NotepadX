#include <gtest/gtest.h>
#include "ipc/SingleInstance.h"

#include <filesystem>
#include <cstring>
#include <sys/socket.h>
#include <sys/un.h>
#include <thread>
#include <unistd.h>
#include <vector>

using namespace notepadx;

class SingleInstanceTest : public ::testing::Test {
protected:
    void SetUp() override {
        testSocketPath_ = std::filesystem::temp_directory_path() / ("notepadx_test_ipc_" + std::to_string(getpid()) + ".sock");
        std::error_code ec;
        std::filesystem::remove(testSocketPath_, ec);
    }

    void TearDown() override {
        std::error_code ec;
        std::filesystem::remove(testSocketPath_, ec);
        std::filesystem::remove(testSocketPath_.string() + ".lock", ec);
    }

    std::filesystem::path testSocketPath_;
};

TEST_F(SingleInstanceTest, SerializationRoundTrip) {
    const std::vector<std::string> files = {
        "/home/user/document.txt",
        "/tmp/space in filename.cpp",
        "relative/path/test.h"
    };

    const std::string payload = SingleInstance::serializePayload(files);
    EXPECT_FALSE(payload.empty());

    const std::vector<std::string> roundTrip = SingleInstance::deserializePayload(payload);
    EXPECT_EQ(roundTrip.size(), files.size());
    for (size_t i = 0; i < files.size(); ++i) {
        EXPECT_EQ(roundTrip[i], files[i]);
    }
}

TEST_F(SingleInstanceTest, EmptyPayloadRoundTrip) {
    const std::vector<std::string> files;
    const std::string payload = SingleInstance::serializePayload(files);
    const std::vector<std::string> roundTrip = SingleInstance::deserializePayload(payload);
    EXPECT_TRUE(roundTrip.empty());
}

TEST_F(SingleInstanceTest, InvalidPayloadDeserialization) {
    const std::vector<std::string> roundTrip = SingleInstance::deserializePayload("not valid json");
    EXPECT_TRUE(roundTrip.empty());
}

TEST_F(SingleInstanceTest, DefaultSocketPathValid) {
    const auto path = SingleInstance::defaultSocketPath();
    EXPECT_FALSE(path.empty());
    EXPECT_EQ(path.extension(), ".sock");
}

TEST_F(SingleInstanceTest, NotifyNonExistentSocketReturnsFalse) {
    SingleInstance client(testSocketPath_);
    EXPECT_FALSE(client.notifyRunningInstance({"test.txt"}));
}

TEST_F(SingleInstanceTest, FullIpcClientServerRoundTrip) {
    SingleInstance server(testSocketPath_);
    std::vector<std::string> receivedFiles;
    bool received = false;

    ASSERT_TRUE(server.startListening([&](const std::vector<std::string>& files) {
        receivedFiles = files;
        received = true;
        return true;
    }));

    EXPECT_TRUE(server.isListening());
    EXPECT_TRUE(std::filesystem::exists(testSocketPath_));

    // Secondary instance
    std::thread clientThread([&]() {
        SingleInstance client(testSocketPath_);
        const bool sent = client.notifyRunningInstance({"first.txt", "second.txt"});
        EXPECT_TRUE(sent);
    });

    EXPECT_TRUE(server.processPendingConnection(2000));
    clientThread.join();

    EXPECT_TRUE(received);
    EXPECT_TRUE(std::filesystem::exists(testSocketPath_));
    ASSERT_EQ(receivedFiles.size(), 2);
    // Relative paths are converted to absolute paths
    EXPECT_TRUE(receivedFiles[0].find("first.txt") != std::string::npos);
    EXPECT_TRUE(receivedFiles[1].find("second.txt") != std::string::npos);

    server.stop();
    EXPECT_FALSE(server.isListening());
    EXPECT_FALSE(std::filesystem::exists(testSocketPath_));
}

TEST_F(SingleInstanceTest, CompetingInstanceCannotRemovePrimaryEndpoint) {
    SingleInstance primary(testSocketPath_);
    ASSERT_TRUE(primary.claimEndpoint());
    {
        SingleInstance contender(testSocketPath_);
        EXPECT_FALSE(contender.claimEndpoint());
    }
    EXPECT_TRUE(primary.isListening());
    EXPECT_TRUE(std::filesystem::exists(testSocketPath_));
}

TEST_F(SingleInstanceTest, PartialRequestDoesNotBlockAnotherClient) {
    SingleInstance server(testSocketPath_);
    std::vector<std::string> received;
    ASSERT_TRUE(server.startListening([&](std::vector<std::string> paths) {
        received = std::move(paths);
        return true;
    }));

    const int stalled = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
    ASSERT_GE(stalled, 0);
    sockaddr_un address{};
    address.sun_family = AF_UNIX;
    std::strncpy(address.sun_path, testSocketPath_.c_str(), sizeof(address.sun_path) - 1);
    ASSERT_EQ(connect(stalled, reinterpret_cast<sockaddr*>(&address), sizeof(address)), 0);
    const char headerFragment = 32;
    ASSERT_EQ(send(stalled, &headerFragment, 1, MSG_NOSIGNAL), 1);

    std::thread healthy([&] {
        SingleInstance client(testSocketPath_);
        EXPECT_TRUE(client.notifyRunningInstance({"healthy.txt"}));
    });
    EXPECT_TRUE(server.processPendingConnection(1000));
    healthy.join();
    close(stalled);
    ASSERT_EQ(received.size(), 1u);
    EXPECT_EQ(std::filesystem::path(received.front()).filename(), "healthy.txt");
}
