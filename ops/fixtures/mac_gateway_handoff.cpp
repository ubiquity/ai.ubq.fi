// A minimal TCP and SQLite worker for the native Mac handoff protocol test.
#include "mac-handoff.hpp"
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <map>
#include <poll.h>
#include <sqlite3.h>
#include <string>
#include <sys/socket.h>
#include <unistd.h>

namespace {
  namespace fs = std::filesystem;
  using Clock = std::chrono::steady_clock;
  constexpr int control = uos::mac_handoff::controlDescriptor;
  constexpr int listener = uos::mac_handoff::listenerDescriptor;
  void check(bool result) { if (!result) throw std::runtime_error("fixture operation failed"); }
  void sendAll(int fd, const std::string& value) {
    std::size_t offset = 0;
    while (offset < value.size()) {
      const auto sent = send(fd, value.data() + offset, value.size() - offset, 0);
      check(sent > 0);
      offset += static_cast<std::size_t>(sent);
    }
  }
  void insert(sqlite3* db, const std::string& statement) {
    if (sqlite3_exec(db, statement.c_str(), nullptr, nullptr, nullptr) != SQLITE_OK) throw std::runtime_error(sqlite3_errmsg(db));
  }
  int work(const fs::path& state, const fs::path& package, std::uint16_t port) {
    uos::mac_handoff::verifyWorkerDescriptors(INADDR_LOOPBACK, port);
    const auto identity = package.filename().string();
    if (identity.front() == '3') return 0;
    const int writer = uos::mac_handoff::lockWriter(state);
    sqlite3* database = nullptr;
    check(sqlite3_open((state / ".data/fixture.sqlite").c_str(), &database) == SQLITE_OK);
    insert(database, "INSERT INTO activations VALUES ('" + identity + "')");
    check(uos::mac_handoff::sendByte(control, 'R'));
    char operation = 0;
    check(recv(control, &operation, 1, 0) == 1 && operation == 'A');
    std::map<int, std::string> streams;
    bool waiting = false;
    Clock::time_point deadline;
    for (;;) {
      if (!streams.empty() && fs::exists(state / "release-streams")) {
        for (const auto& [fd, id] : streams) {
          insert(database, "INSERT INTO streams VALUES ('" + id + "','" + identity + "')");
          sendAll(fd, "data: complete " + id + "\n\n");
          (void)close(fd);
        }
        streams.clear();
      }
      if (waiting && streams.empty()) {
        (void)close(listener);
        if (fs::exists(state / "stall-retirement")) {
          fs::remove(state / "stall-retirement");
          check(uos::mac_handoff::sendByte(control, uos::mac_handoff::safeRetirement));
          std::ofstream(state / "retirement-stalled");
          // Model a process stuck with the writer still held after ACK.
          for (;;) (void)pause();
        }
        check(sqlite3_close(database) == SQLITE_OK);
        (void)close(writer);
        check(uos::mac_handoff::sendByte(control, uos::mac_handoff::safeRetirement));
        return 0;
      }
      if (waiting && Clock::now() >= deadline) {
        check(uos::mac_handoff::sendByte(control, 'B'));
        waiting = false;
      }
      pollfd fds[]{{control, POLLIN, 0}, {listener, POLLIN, 0}};
      const int events = poll(fds, 2, 10);
      if (events < 0) return 70;
      if (fds[0].revents & POLLIN) {
        if (recv(control, &operation, 1, 0) != 1) return 0;
        check(operation == 'Q');
        std::ofstream(state / "quiesce-requested");
        deadline = Clock::now() + std::chrono::seconds(2);
        waiting = true;
      }
      if (!(fds[1].revents & POLLIN)) continue;
      const int fd = accept(listener, nullptr, nullptr);
      check(fd >= 0);
      char bytes[4096];
      const auto length = recv(fd, bytes, sizeof(bytes), 0);
      if (length <= 0) { (void)close(fd); continue; }
      const std::string request(bytes, static_cast<std::size_t>(length));
      static const std::string head = "HTTP/1.1 200 OK\r\nConnection: close\r\n";
      if (request.starts_with("GET /events/")) {
        const auto id = request.substr(12, request.find(' ', 12) - 12);
        check(id.size() == 1 && id.find_first_not_of("01234567") == std::string::npos);
        const auto start = "data: start " + identity + "\n\n";
        const auto end = "data: complete " + id + "\n\n";
        sendAll(fd, head + "Content-Type: text/event-stream\r\nContent-Length: " + std::to_string(start.size() + end.size()) + "\r\n\r\n" + start);
        streams.emplace(fd, id);
      } else {
        sendAll(fd, head + "Content-Length: 40\r\n\r\n" + identity);
        (void)close(fd);
      }
    }
  }
}

int main(int argc, char** argv) {
  try {
    if (argc != 4) return 64;
    const char* configured = std::getenv("HANDOFF_PORT");
    if (!configured) return 64;
    const auto port = static_cast<std::uint16_t>(std::stoi(configured));
    if (std::string_view(argv[1]) == uos::mac_handoff::workerArgument) return work(argv[2], argv[3], port);
    return uos::mac_handoff::supervise(argv[2], argv[3], INADDR_LOOPBACK, port);
  } catch (const std::exception& error) {
    std::fprintf(stderr, "%s\n", error.what());
    return 1;
  }
}
