// Copyright 2026 sendspin-cpp-cli Contributors
//
// Licensed under the Apache License, Version 2.0 (the "License");
// you may not use this file except in compliance with the License.
// You may obtain a copy of the License at
//
//     http://www.apache.org/licenses/LICENSE-2.0
//
// Unless required by applicable law or agreed to in writing, software
// distributed under the License is distributed on an "AS IS" BASIS,
// WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
// See the License for the specific language governing permissions and
// limitations under the License.

/// exchange_control_request against no socket, and against a live ControlSocket.

#include "control.h"

#include "posix_compat.h"

#include <gtest/gtest.h>
#include <sys/stat.h>

#ifndef _WIN32
#include <fcntl.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>

#include <cerrno>
#include <cstring>
#include <vector>
#endif

#include <atomic>
#include <chrono>
#include <cstdio>
#include <future>
#include <mutex>
#include <string>
#include <thread>

namespace sendspin_cli {
namespace {

/// A scratch directory under the build tree, per test, removed afterwards.
class ScratchDir {
public:
    ScratchDir() {
        this->path_ =
            "cx-" + std::to_string(getpid()) + "-" + std::to_string(ScratchDir::next_id());
        this->created_ = ::mkdir(this->path_.c_str(), 0700) == 0;
    }

    ~ScratchDir() {
        std::remove(this->socket_path().c_str());
        std::remove((this->socket_path() + ".lock").c_str());
        ::rmdir(this->path_.c_str());
    }

    ScratchDir(const ScratchDir&) = delete;
    ScratchDir& operator=(const ScratchDir&) = delete;

    bool created() const {
        return this->created_;
    }

    /// Where a socket would live; short, because sun_path is ~108 bytes.
    std::string socket_path() const {
        return this->path_ + "/s";
    }

private:
    static int next_id() {
        static int id = 0;
        return ++id;
    }

    std::string path_;
    bool created_{false};
};

/// Answers every request with a fixed reply.
class FixedHandler : public ControlHandler {
public:
    explicit FixedHandler(std::string reply) : reply_(std::move(reply)) {}

    std::string handle_control_request(const std::string& /*line*/) override {
        return this->reply_;
    }

    std::string watch_status() override {
        return "";
    }

private:
    std::string reply_;
};

/// Answers every request with the status-kv payload the test last set, as the daemon does.
class WatchHandler : public ControlHandler {
public:
    std::string handle_control_request(const std::string& /*line*/) override {
        return encode_control_reply(ControlStatus::Ok, "", this->watch_status());
    }

    std::string watch_status() override {
        const std::lock_guard<std::mutex> lock(this->mutex_);
        return this->payload_;
    }

    void set(std::string payload) {
        const std::lock_guard<std::mutex> lock(this->mutex_);
        this->payload_ = std::move(payload);
    }

private:
    std::mutex mutex_;
    std::string payload_{"version=1\nposition_ms=0\ngroup_volume=40\n"};
};

/// A ControlSocket pumped on its own thread until destruction.
class PumpedSocket {
public:
    PumpedSocket(const std::string& path, ControlHandler& handler) {
        std::string error;
        this->opened_ = this->socket_.open(path, error) == ControlSocketStatus::Ok;
        if (!this->opened_) {
            return;
        }
        this->thread_ = std::thread([this, &handler] {
            const auto start = std::chrono::steady_clock::now();
            while (!this->stop_.load()) {
                const auto elapsed = std::chrono::steady_clock::now() - start;
                this->socket_.poll(
                    std::chrono::duration_cast<std::chrono::milliseconds>(elapsed).count(),
                    handler);
                std::this_thread::sleep_for(std::chrono::milliseconds(2));
            }
        });
    }

    ~PumpedSocket() {
        this->stop_.store(true);
        if (this->thread_.joinable()) {
            this->thread_.join();
        }
        this->socket_.close();
    }

    PumpedSocket(const PumpedSocket&) = delete;
    PumpedSocket& operator=(const PumpedSocket&) = delete;

    bool opened() const {
        return this->opened_;
    }

private:
    ControlSocket socket_;
    std::atomic<bool> stop_{false};
    std::thread thread_;
    bool opened_{false};
};

TEST(ControlExchange, AMissingSocketIsNoDaemonAndNotDenied) {
    const ScratchDir dir;
    ASSERT_TRUE(dir.created());

    const ControlExchange result =
        exchange_control_request(ControlRequest{}, dir.socket_path(), "");
    EXPECT_EQ(result.status, ControlStatus::NoDaemon);
    EXPECT_FALSE(result.denied);
    EXPECT_FALSE(result.reason.empty());
}

TEST(ControlExchange, AReplyIsSplitIntoStatusAndPayload) {
    const ScratchDir dir;
    ASSERT_TRUE(dir.created());
    FixedHandler handler(encode_control_reply(ControlStatus::Ok, "", "a=1\n"));
    const PumpedSocket pumped(dir.socket_path(), handler);
    ASSERT_TRUE(pumped.opened());

    const ControlExchange result =
        exchange_control_request(ControlRequest{}, dir.socket_path(), "");
    EXPECT_EQ(result.status, ControlStatus::Ok);
    EXPECT_EQ(result.payload, "a=1\n");
    EXPECT_TRUE(result.reason.empty());
    EXPECT_FALSE(result.denied);
}

TEST(ControlExchange, AnErrorReplyCarriesItsReason) {
    const ScratchDir dir;
    ASSERT_TRUE(dir.created());
    FixedHandler handler(encode_control_reply(ControlStatus::Unsupported, "nope", ""));
    const PumpedSocket pumped(dir.socket_path(), handler);
    ASSERT_TRUE(pumped.opened());

    const ControlExchange result =
        exchange_control_request(ControlRequest{}, dir.socket_path(), "");
    EXPECT_EQ(result.status, ControlStatus::Unsupported);
    EXPECT_EQ(result.reason, "nope");
    EXPECT_TRUE(result.payload.empty());
}

TEST(ControlExchange, APlayerThatNeverAnswersTimesOut) {
    const ScratchDir dir;
    ASSERT_TRUE(dir.created());
    // Bound but never pumped: the connection waits in the backlog and nothing ever replies.
    ControlSocket socket;
    std::string error;
    ASSERT_EQ(socket.open(dir.socket_path(), error), ControlSocketStatus::Ok) << error;

    std::promise<ControlExchange> promise;
    std::future<ControlExchange> future = promise.get_future();
    const auto start = std::chrono::steady_clock::now();
    std::thread client([&promise, &dir] {
        promise.set_value(exchange_control_request(ControlRequest{}, dir.socket_path(), ""));
    });
    const bool answered = future.wait_for(std::chrono::seconds(6)) == std::future_status::ready;
    if (!answered) {
        // Closing the listener resets the waiting connection, so the client returns and joins.
        socket.close();
    }
    client.join();
    const auto elapsed = std::chrono::steady_clock::now() - start;

    ASSERT_TRUE(answered) << "the exchange was still waiting after 6 s";
    const ControlExchange result = future.get();
    EXPECT_EQ(result.status, ControlStatus::Failed);
    EXPECT_EQ(result.reason, "the player did not answer within 3 s");
    EXPECT_GE(elapsed, std::chrono::milliseconds(2500));
    EXPECT_LT(elapsed, std::chrono::milliseconds(4500));
}

#ifndef _WIN32
/// Reads from `fd` until `text` has arrived or `timeout` passes; returns everything read.
std::string read_until(int fd, const std::string& text, std::chrono::milliseconds timeout) {
    std::string received;
    const auto deadline = std::chrono::steady_clock::now() + timeout;
    while (received.find(text) == std::string::npos &&
           std::chrono::steady_clock::now() < deadline) {
        char buffer[1024];
        const long read_bytes = ::recv(fd, buffer, sizeof(buffer), MSG_DONTWAIT);
        if (read_bytes > 0) {
            received.append(buffer, static_cast<size_t>(read_bytes));
        } else if (read_bytes == 0) {
            break;
        } else {
            std::this_thread::sleep_for(std::chrono::milliseconds(5));
        }
    }
    return received;
}

/// A raw connection that has sent `line`.
int connect_and_send(const std::string& path, const std::string& line) {
    const int fd = ::socket(AF_UNIX, SOCK_STREAM, 0);
    if (fd < 0) {
        return -1;
    }
    sockaddr_un address = {};
    address.sun_family = AF_UNIX;
    std::strncpy(address.sun_path, path.c_str(), sizeof(address.sun_path) - 1);
    if (::connect(fd, reinterpret_cast<const sockaddr*>(&address), sizeof(address)) != 0 ||
        ::write(fd, line.data(), line.size()) != static_cast<ssize_t>(line.size())) {
        ::close(fd);
        return -1;
    }
    return fd;
}

TEST(ControlWatch, SendsABlockOnConnectAndAgainOnEveryChange) {
    const ScratchDir dir;
    ASSERT_TRUE(dir.created());
    WatchHandler handler;
    const PumpedSocket pumped(dir.socket_path(), handler);
    ASSERT_TRUE(pumped.opened());

    const int fd = connect_and_send(dir.socket_path(), "watch\n");
    ASSERT_GE(fd, 0);
    EXPECT_EQ(read_until(fd, "\n\n", std::chrono::seconds(2)),
              "ok\nversion=1\nposition_ms=0\ngroup_volume=40\n\n");

    handler.set("version=1\nposition_ms=0\ngroup_volume=25\n");
    EXPECT_EQ(read_until(fd, "\n\n", std::chrono::seconds(2)),
              "version=1\nposition_ms=0\ngroup_volume=25\n\n");
    ::close(fd);
}

TEST(ControlWatch, AHalfClosedRequestStillReceivesTheFirstBlockAndChanges) {
    for (const char* request : {"watch\n", "watch"}) {
        const ScratchDir dir;
        ASSERT_TRUE(dir.created());
        WatchHandler handler;
        ControlSocket socket;
        std::string error;
        ASSERT_EQ(socket.open(dir.socket_path(), error), ControlSocketStatus::Ok) << error;

        const int fd = connect_and_send(dir.socket_path(), request);
        ASSERT_GE(fd, 0);
        ASSERT_EQ(::shutdown(fd, SHUT_WR), 0);
        socket.poll(0, handler);
        EXPECT_EQ(read_until(fd, "\n\n", std::chrono::seconds(1)),
                  "ok\nversion=1\nposition_ms=0\ngroup_volume=40\n\n");

        handler.set("version=1\nposition_ms=0\ngroup_volume=25\n");
        socket.poll(WATCH_INTERVAL_MS, handler);
        EXPECT_EQ(read_until(fd, "\n\n", std::chrono::seconds(1)),
                  "version=1\nposition_ms=0\ngroup_volume=25\n\n");
        ::close(fd);
    }
}

TEST(ControlWatch, DisconnectedWatchersReleaseTheirSlotsWithoutAStatusChange) {
    const ScratchDir dir;
    ASSERT_TRUE(dir.created());
    WatchHandler handler;
    ControlSocket socket;
    std::string error;
    ASSERT_EQ(socket.open(dir.socket_path(), error), ControlSocketStatus::Ok) << error;

    for (size_t i = 0; i <= MAX_CONTROL_CONNECTIONS; ++i) {
        const int fd = connect_and_send(dir.socket_path(), "watch\n");
        ASSERT_GE(fd, 0);
        socket.poll(0, handler);
        EXPECT_EQ(read_until(fd, "\n\n", std::chrono::seconds(1)),
                  "ok\nversion=1\nposition_ms=0\ngroup_volume=40\n\n");
        ::close(fd);
        socket.poll(0, handler);
    }
}

TEST(ControlWatch, APositionThatMovesOnItsOwnSendsNothing) {
    const ScratchDir dir;
    ASSERT_TRUE(dir.created());
    WatchHandler handler;
    const PumpedSocket pumped(dir.socket_path(), handler);
    ASSERT_TRUE(pumped.opened());

    const int fd = connect_and_send(dir.socket_path(), "watch\n");
    ASSERT_GE(fd, 0);
    ASSERT_FALSE(read_until(fd, "\n\n", std::chrono::seconds(2)).empty());

    handler.set("version=1\nposition_ms=5000\ngroup_volume=40\n");
    EXPECT_EQ(read_until(fd, "\n\n", std::chrono::milliseconds(5 * WATCH_INTERVAL_MS)), "");

    // The next block carries the position as it is then.
    handler.set("version=1\nposition_ms=6000\ngroup_volume=10\n");
    EXPECT_EQ(read_until(fd, "\n\n", std::chrono::seconds(2)),
              "version=1\nposition_ms=6000\ngroup_volume=10\n\n");
    ::close(fd);
}

TEST(ControlWatch, OtherRequestsAreStillAnsweredOnceAndClosed) {
    const ScratchDir dir;
    ASSERT_TRUE(dir.created());
    WatchHandler handler;
    const PumpedSocket pumped(dir.socket_path(), handler);
    ASSERT_TRUE(pumped.opened());

    const int fd = connect_and_send(dir.socket_path(), "status-kv\n");
    ASSERT_GE(fd, 0);
    // read_until() stops at end of stream, so a kept connection would run into the timeout.
    const auto start = std::chrono::steady_clock::now();
    EXPECT_EQ(read_until(fd, "never", std::chrono::seconds(2)),
              "ok\nversion=1\nposition_ms=0\ngroup_volume=40\n");
    EXPECT_LT(std::chrono::steady_clock::now() - start, std::chrono::seconds(1));
    ::close(fd);
}

TEST(ControlWatch, TheSubcommandPrintsEveryBlockUntilThePlayerCloses) {
    const ScratchDir dir;
    ASSERT_TRUE(dir.created());
    WatchHandler handler;
    std::FILE* out = std::tmpfile();
    ASSERT_NE(out, nullptr);
    std::future<ControlStatus> watching;
    {
        const PumpedSocket pumped(dir.socket_path(), handler);
        ASSERT_TRUE(pumped.opened());
        ControlRequest request;
        request.command = ControlCommand::Watch;
        watching = std::async(std::launch::async, [&dir, request, out] {
            return run_control_subcommand(request, dir.socket_path(), "", out);
        });
        std::this_thread::sleep_for(std::chrono::milliseconds(5 * WATCH_INTERVAL_MS));
        handler.set("version=1\nposition_ms=0\ngroup_volume=25\n");
        std::this_thread::sleep_for(std::chrono::milliseconds(5 * WATCH_INTERVAL_MS));
    }
    ASSERT_EQ(watching.wait_for(std::chrono::seconds(4)), std::future_status::ready)
        << "the watch did not end when the player closed";
    EXPECT_EQ(watching.get(), ControlStatus::Failed);

    std::rewind(out);
    std::string printed;
    char buffer[256];
    size_t read_bytes = 0;
    while ((read_bytes = std::fread(buffer, 1, sizeof(buffer), out)) > 0) {
        printed.append(buffer, read_bytes);
    }
    std::fclose(out);
    EXPECT_EQ(printed, "version=1\nposition_ms=0\ngroup_volume=40\n\n"
                       "version=1\nposition_ms=0\ngroup_volume=25\n\n");
}
#endif

#ifdef __linux__
// Linux only: there a connect to a full backlog waits for room, bounded only by SO_SNDTIMEO.
// Windows and macOS refuse it at once, so nothing can hang there.
TEST(ControlExchange, AFullBacklogTimesOutTheConnect) {
    const ScratchDir dir;
    ASSERT_TRUE(dir.created());
    // Bound but never pumped, so nothing ever leaves the accept backlog.
    ControlSocket socket;
    std::string error;
    ASSERT_EQ(socket.open(dir.socket_path(), error), ControlSocketStatus::Ok) << error;

    sockaddr_un address = {};
    address.sun_family = AF_UNIX;
    std::strncpy(address.sun_path, dir.socket_path().c_str(), sizeof(address.sun_path) - 1);
    std::vector<int> fillers;
    bool full = false;
    while (!full && fillers.size() < 64) {
        const int fd = ::socket(AF_UNIX, SOCK_STREAM, 0);
        ASSERT_GE(fd, 0);
        ASSERT_EQ(::fcntl(fd, F_SETFL, ::fcntl(fd, F_GETFL, 0) | O_NONBLOCK), 0);
        if (::connect(fd, reinterpret_cast<const sockaddr*>(&address), sizeof(address)) == 0) {
            fillers.push_back(fd);
            continue;
        }
        const int reason = errno;
        ::close(fd);
        ASSERT_TRUE(reason == EAGAIN || reason == EWOULDBLOCK) << std::strerror(reason);
        full = true;
    }
    ASSERT_TRUE(full) << "the backlog never filled";

    std::promise<ControlExchange> promise;
    std::future<ControlExchange> future = promise.get_future();
    const auto start = std::chrono::steady_clock::now();
    std::thread client([&promise, &dir] {
        promise.set_value(exchange_control_request(ControlRequest{}, dir.socket_path(), ""));
    });
    const bool answered = future.wait_for(std::chrono::seconds(6)) == std::future_status::ready;
    if (!answered) {
        // Closing the listener wakes the waiting connect, so the client returns and joins.
        socket.close();
    }
    client.join();
    const auto elapsed = std::chrono::steady_clock::now() - start;
    for (const int fd : fillers) {
        ::close(fd);
    }

    ASSERT_TRUE(answered) << "the connect was still waiting after 6 s";
    const ControlExchange result = future.get();
    EXPECT_EQ(result.status, ControlStatus::Failed);
    EXPECT_EQ(result.reason, "the player did not answer within 3 s");
    EXPECT_GE(elapsed, std::chrono::milliseconds(2500));
    EXPECT_LT(elapsed, std::chrono::milliseconds(4500));
}

TEST(ControlExchange, OneDeadlineCoversADelayedAcceptAndASilentPeer) {
    const ScratchDir dir;
    ASSERT_TRUE(dir.created());
    // A listener of our own, so the test decides when a backlog slot frees and never replies.
    const int listener = ::socket(AF_UNIX, SOCK_STREAM, 0);
    ASSERT_GE(listener, 0);
    sockaddr_un address = {};
    address.sun_family = AF_UNIX;
    std::strncpy(address.sun_path, dir.socket_path().c_str(), sizeof(address.sun_path) - 1);
    ASSERT_EQ(::bind(listener, reinterpret_cast<const sockaddr*>(&address), sizeof(address)), 0);
    ASSERT_EQ(::listen(listener, 1), 0);

    std::vector<int> fillers;
    bool full = false;
    while (!full && fillers.size() < 64) {
        const int fd = ::socket(AF_UNIX, SOCK_STREAM, 0);
        ASSERT_GE(fd, 0);
        ASSERT_EQ(::fcntl(fd, F_SETFL, ::fcntl(fd, F_GETFL, 0) | O_NONBLOCK), 0);
        if (::connect(fd, reinterpret_cast<const sockaddr*>(&address), sizeof(address)) == 0) {
            fillers.push_back(fd);
            continue;
        }
        ::close(fd);
        full = true;
    }
    ASSERT_TRUE(full) << "the backlog never filled";

    std::promise<ControlExchange> promise;
    std::future<ControlExchange> future = promise.get_future();
    const auto start = std::chrono::steady_clock::now();
    std::thread client([&promise, &dir] {
        promise.set_value(exchange_control_request(ControlRequest{}, dir.socket_path(), ""));
    });
    // Free one slot halfway through: the client connects, and then nothing ever answers.
    std::this_thread::sleep_for(std::chrono::milliseconds(1500));
    const int accepted = ::accept(listener, nullptr, nullptr);
    const bool answered = future.wait_for(std::chrono::seconds(6)) == std::future_status::ready;
    ::close(listener);
    client.join();
    const auto elapsed = std::chrono::steady_clock::now() - start;
    if (accepted >= 0) {
        ::close(accepted);
    }
    for (const int fd : fillers) {
        ::close(fd);
    }

    ASSERT_GE(accepted, 0);
    ASSERT_TRUE(answered) << "the exchange was still waiting after 7.5 s";
    const ControlExchange result = future.get();
    EXPECT_EQ(result.status, ControlStatus::Failed);
    EXPECT_EQ(result.reason, "the player did not answer within 3 s");
    EXPECT_GE(elapsed, std::chrono::milliseconds(2500));
    EXPECT_LT(elapsed, std::chrono::milliseconds(3500));
}
#endif

}  // namespace
}  // namespace sendspin_cli
