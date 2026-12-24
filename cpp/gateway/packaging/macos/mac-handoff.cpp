#include "mac-handoff.hpp"

#include <cerrno>
#include <chrono>
#include <csignal>
#include <cstdio>
#include <cstring>
#include <fcntl.h>
#include <poll.h>
#include <spawn.h>
#include <sstream>
#include <stdexcept>
#include <string>
#include <string_view>
#include <sys/file.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <sys/wait.h>
#include <system_error>
#include <unistd.h>
#include <utility>

#ifdef __APPLE__
#include <crt_externs.h>
#include <sys/event.h>
#else
extern char** environ;
#endif

namespace uos::mac_handoff {
  namespace {
    namespace fs = std::filesystem;
    using Clock = std::chrono::steady_clock;
    constexpr std::string_view workerArgument = "--mac-service-worker";
    constexpr char controlPath[] = ".handoff.sock";
    constexpr int handoffStartMs = 5000;
    constexpr int initialStartMs = 30000;
    volatile std::sig_atomic_t stopping = 0;

    void stop(int) { stopping = 1; }

    [[noreturn]] void systemFailure(const char* operation) {
      throw std::system_error(errno, std::generic_category(), operation);
    }

    void require(bool condition, const char* message) {
      if (!condition) throw std::runtime_error(message);
    }

    class Descriptor {
    public:
      explicit Descriptor(int value = -1) : value_(value) {}
      ~Descriptor() { reset(); }
      Descriptor(const Descriptor&) = delete;
      Descriptor& operator=(const Descriptor&) = delete;
      Descriptor(Descriptor&& other) noexcept : value_(other.release()) {}
      Descriptor& operator=(Descriptor&& other) noexcept {
        if (this != &other) {
          reset();
          value_ = other.release();
        }
        return *this;
      }
      int get() const { return value_; }
      int release() { return std::exchange(value_, -1); }
      void reset() {
        if (value_ >= 0) (void)::close(release());
      }
    private:
      int value_;
    };

    Descriptor ownedDescriptor(int raw) {
      if (raw < 0) systemFailure("open Mac gateway handoff descriptor");
      Descriptor descriptor(raw);
      // Reserve 3 and 4 only inside the child, without dup2 action collisions.
      const int duplicate = ::fcntl(descriptor.get(), F_DUPFD_CLOEXEC, 5);
      if (duplicate < 0) systemFailure("reserve Mac gateway handoff descriptor");
      return Descriptor(duplicate);
    }

    Descriptor ownerLock(const fs::path& path) {
      auto lock = ownedDescriptor(::open(path.c_str(), O_CREAT | O_NOFOLLOW | O_RDWR | O_CLOEXEC, 0600));
      struct stat info {};
      require(::fstat(lock.get(), &info) == 0 && S_ISREG(info.st_mode) && info.st_uid == ::getuid() && (info.st_mode & 0077) == 0,
              "invalid private Mac gateway handoff lock");
      if (::flock(lock.get(), LOCK_EX | LOCK_NB) != 0) systemFailure("lock Mac gateway handoff state");
      return lock;
    }

    void suppressPipeSignal(int fd) {
#ifdef __APPLE__
      const int enabled = 1;
      if (::setsockopt(fd, SOL_SOCKET, SO_NOSIGPIPE, &enabled, sizeof(enabled)) != 0) systemFailure("set SO_NOSIGPIPE");
#else
      (void)fd;
#endif
    }

    ssize_t sendData(int fd, const void* bytes, std::size_t size) noexcept {
#ifdef __APPLE__
      return ::send(fd, bytes, size, 0);
#else
      return ::send(fd, bytes, size, MSG_NOSIGNAL);
#endif
    }

    Descriptor bindListener(in_addr_t address, std::uint16_t port) {
      auto listener = ownedDescriptor(::socket(AF_INET, SOCK_STREAM, 0));
      const int reuse = 1;
      if (::setsockopt(listener.get(), SOL_SOCKET, SO_REUSEADDR, &reuse, sizeof(reuse)) != 0) systemFailure("set SO_REUSEADDR");
      sockaddr_in endpoint {};
      endpoint.sin_family = AF_INET;
      endpoint.sin_addr.s_addr = htonl(address);
      endpoint.sin_port = htons(port);
      if (::bind(listener.get(), reinterpret_cast<const sockaddr*>(&endpoint), sizeof(endpoint)) != 0 || ::listen(listener.get(), 511) != 0)
        systemFailure("bind Mac gateway public listener");
      return listener;
    }

    Descriptor bindControl() {
      struct stat info {};
      if (::lstat(controlPath, &info) == 0) {
        require(S_ISSOCK(info.st_mode) && info.st_uid == ::getuid(), "unexpected Mac gateway control path");
        if (::unlink(controlPath) != 0) systemFailure("remove stale Mac gateway control socket");
      } else if (errno != ENOENT) {
        systemFailure("inspect Mac gateway control path");
      }
      auto listener = ownedDescriptor(::socket(AF_UNIX, SOCK_STREAM, 0));
      sockaddr_un endpoint {};
      endpoint.sun_family = AF_UNIX;
      std::memcpy(endpoint.sun_path, controlPath, sizeof(controlPath));
      if (::bind(listener.get(), reinterpret_cast<const sockaddr*>(&endpoint), sizeof(endpoint)) != 0 ||
          ::chmod(controlPath, 0600) != 0 || ::listen(listener.get(), 8) != 0)
        systemFailure("bind Mac gateway control listener");
      return listener;
    }

    bool ownerConnected(int fd) {
#ifdef __APPLE__
      uid_t uid = 0;
      gid_t gid = 0;
      return ::getpeereid(fd, &uid, &gid) == 0 && uid == ::getuid();
#else
      struct ucred credentials {};
      socklen_t size = sizeof(credentials);
      return ::getsockopt(fd, SOL_SOCKET, SO_PEERCRED, &credentials, &size) == 0 && credentials.uid == ::getuid();
#endif
    }

    bool identityValid(std::string_view identity) {
      return identity.size() == 40 && identity.find_first_not_of("0123456789abcdef") == std::string_view::npos;
    }

    std::string target(std::string_view identity) { return "releases/" + std::string(identity); }

    fs::path releasePath(const fs::path& service, std::string_view identity) {
      require(identityValid(identity), "invalid Mac gateway release identity");
      const auto expected = service / target(identity);
      require(fs::canonical(expected) == expected, "release is outside the immutable Mac gateway directory");
      const auto binary = expected / "bin/uos-gateway";
      require(fs::canonical(binary) == binary, "gateway executable is outside the selected release");
      struct stat info {};
      require(::lstat(binary.c_str(), &info) == 0 && S_ISREG(info.st_mode) && info.st_uid == ::getuid() &&
                (info.st_mode & 0022) == 0 && ::access(binary.c_str(), X_OK) == 0,
              "invalid Mac gateway executable");
      return expected;
    }

    void select(std::string_view previous, std::string_view next) {
      require(fs::read_symlink("current") == target(previous), "Mac gateway release selector changed during handoff");
      const auto temp = ".handoff-current-" + std::to_string(::getpid());
      fs::create_symlink(target(next), temp);
      if (::rename(temp.c_str(), "current") != 0) {
        const int error = errno;
        (void)::unlink(temp.c_str());
        throw std::system_error(error, std::generic_category(), "select Mac gateway release");
      }
    }

    bool readable(int fd, Clock::time_point deadline) {
      for (;;) {
        const auto remaining = std::chrono::duration_cast<std::chrono::milliseconds>(deadline - Clock::now()).count();
        if (stopping || remaining <= 0) return false;
        pollfd event{fd, POLLIN, 0};
        const int available = ::poll(&event, 1, static_cast<int>(remaining));
        if (available < 0 && errno == EINTR) continue;
        if (available < 0) systemFailure("poll Mac gateway handoff");
        return available == 1;
      }
    }

    char receiveByte(int fd, Clock::time_point deadline) {
      if (!readable(fd, deadline)) return 0;
      char message = 0;
      return ::recv(fd, &message, 1, 0) == 1 ? message : '\0';
    }

    struct Worker {
      pid_t pid = -1;
      Descriptor control;
      bool active = false;

      bool reap() {
        if (pid < 0) return false;
        // Once an active worker has promised to drain, its process exit is the
        // fence for completing all KV writes and opening the next writer.
        int status = 0;
        while (::waitpid(pid, &status, 0) < 0) {
          if (errno != EINTR) systemFailure("reap Mac gateway worker");
        }
        pid = -1;
        active = false;
        control.reset();
        return WIFEXITED(status) && WEXITSTATUS(status) == 0;
      }

      bool awaitExit(int timeoutMs) const {
#ifdef __APPLE__
        const auto queue = ownedDescriptor(::kqueue());
        struct kevent registration {};
        struct kevent exited {};
        EV_SET(&registration, static_cast<uintptr_t>(pid), EVFILT_PROC, EV_ADD | EV_ONESHOT, NOTE_EXIT, 0, nullptr);
        const timespec timeout{timeoutMs / 1000, (timeoutMs % 1000) * 1'000'000L};
        const int count = ::kevent(queue.get(), &registration, 1, &exited, 1, &timeout);
        return (count == 1 && (!(exited.flags & EV_ERROR) || exited.data == ESRCH)) || (count == -1 && errno == ESRCH);
#else
        pollfd event{control.get(), POLLIN, 0};
        return ::poll(&event, 1, timeoutMs) > 0 && (event.revents & (POLLHUP | POLLERR));
#endif
      }

      void terminate() {
        if (pid < 0) return;
        // A staged worker has not accepted a public connection. TERM still
        // gives it an opportunity to close startup state and the writer lock.
        if (::kill(pid, SIGTERM) != 0 && errno != ESRCH) systemFailure("terminate Mac gateway worker");
        if (!active && !awaitExit(handoffStartMs)) (void)::kill(pid, SIGKILL);
        (void)reap();
      }

    };

    Worker startWorker(int listener, const fs::path& state, const fs::path& package, int timeoutMs = handoffStartMs) {
      int channels[2];
      if (::socketpair(AF_UNIX, SOCK_STREAM, 0, channels) != 0) systemFailure("create gateway worker channel");
      Descriptor right(channels[1]);
      auto parent = ownedDescriptor(channels[0]);
      auto child = ownedDescriptor(right.release());
      suppressPipeSignal(parent.get());
      suppressPipeSignal(child.get());
      auto executable = (package / "bin/uos-gateway").string();
      auto stateText = state.string();
      auto packageText = package.string();
      std::string mode(workerArgument);
      char* args[]{executable.data(), mode.data(), stateText.data(), packageText.data(), nullptr};
      posix_spawn_file_actions_t actions;
      int result = ::posix_spawn_file_actions_init(&actions);
      if (result != 0) throw std::system_error(result, std::generic_category(), "prepare Mac gateway spawn");
      result = ::posix_spawn_file_actions_adddup2(&actions, listener, listenerDescriptor);
      if (result == 0) result = ::posix_spawn_file_actions_adddup2(&actions, child.get(), controlDescriptor);
      pid_t pid = -1;
#ifdef __APPLE__
      posix_spawnattr_t attributes;
      const int attributeError = ::posix_spawnattr_init(&attributes);
      if (result == 0) result = attributeError;
      if (result == 0) result = ::posix_spawnattr_setflags(&attributes, POSIX_SPAWN_CLOEXEC_DEFAULT);
      for (int standard = 0; result == 0 && standard < 3; ++standard) {
        if (::fcntl(standard, F_GETFD) != -1) result = ::posix_spawn_file_actions_addinherit_np(&actions, standard);
      }
      if (result == 0) result = ::posix_spawn(&pid, executable.c_str(), &actions, &attributes, args, *_NSGetEnviron());
      if (attributeError == 0) ::posix_spawnattr_destroy(&attributes);
#else
      if (result == 0) result = ::posix_spawn(&pid, executable.c_str(), &actions, nullptr, args, environ);
#endif
      ::posix_spawn_file_actions_destroy(&actions);
      if (result != 0) throw std::system_error(result, std::generic_category(), "start immutable Mac gateway worker");
      child.reset();
      Worker worker{pid, std::move(parent)};
      const auto started = Clock::now();
      const auto deadline = started + std::chrono::milliseconds(timeoutMs);
      if (receiveByte(worker.control.get(), deadline) != ready) {
        const auto elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(Clock::now() - started).count();
        worker.terminate();
        throw std::runtime_error("Mac gateway worker " + std::to_string(pid) + " did not become ready after " + std::to_string(elapsed) + " ms");
      }
      return worker;
    }

    void startAccepting(Worker& worker) {
      require(sendByte(worker.control.get(), accept), "gateway worker closed before activation");
      worker.active = true;
    }

    void reply(int fd, const std::string& message) { (void)sendData(fd, message.data(), message.size()); }

    void status(int fd, const Worker& worker, const std::string& identity) {
      reply(fd, "UOS_MAC_HANDOFF_V1 " + std::to_string(::getpid()) + " " + std::to_string(worker.pid) + " " + identity + "\n");
    }

    std::string command(int fd) {
      const auto deadline = Clock::now() + std::chrono::seconds(1);
      std::string line;
      for (char c; line.size() < 100 && (c = receiveByte(fd, deadline)) != 0;) {
        if (c == '\n') return line;
        line.push_back(c);
      }
      return {};
    }

    bool callerConnected(int client) {
      char byte = 0;
      const auto received = ::recv(client, &byte, 1, MSG_PEEK | MSG_DONTWAIT);
      return received < 0 && (errno == EAGAIN || errno == EWOULDBLOCK);
    }

    bool drain(Worker& worker) {
      require(sendByte(worker.control.get(), quiesce), "Mac gateway worker cannot receive quiesce command");
      const auto deadline = Clock::now() + std::chrono::milliseconds(idleDeadlineMs + 1000);
      const char result = receiveByte(worker.control.get(), deadline);
      if (result == busy) return false;
      require(result == draining, "Mac gateway worker did not acknowledge quiesce");
      require(worker.reap(), "retiring Mac gateway worker did not close cleanly");
      return true;
    }
  }

  int lockWriter(const fs::path& state) { return ownerLock(state / ".data/.mac-writer.lock").release(); }

  bool sendByte(int descriptor, char message) noexcept { return sendData(descriptor, &message, 1) == 1; }

  void verifyWorkerDescriptors() {
    sockaddr_in address {};
    socklen_t addressSize = sizeof(address);
    int listening = 0;
    socklen_t optionSize = sizeof(listening);
    require(::getsockname(listenerDescriptor, reinterpret_cast<sockaddr*>(&address), &addressSize) == 0 && address.sin_family == AF_INET &&
              ntohs(address.sin_port) == servicePort && address.sin_addr.s_addr == htonl(INADDR_ANY) &&
              ::getsockopt(listenerDescriptor, SOL_SOCKET, SO_ACCEPTCONN, &listening, &optionSize) == 0 && listening,
            "invalid inherited Mac gateway listener");
    sockaddr_storage peer {};
    socklen_t size = sizeof(peer);
    require(::getpeername(controlDescriptor, reinterpret_cast<sockaddr*>(&peer), &size) == 0 && peer.ss_family == AF_UNIX && ownerConnected(controlDescriptor),
            "invalid inherited Mac gateway control channel");
    if (::fcntl(listenerDescriptor, F_SETFD, FD_CLOEXEC) != 0 || ::fcntl(controlDescriptor, F_SETFD, FD_CLOEXEC) != 0)
      systemFailure("protect worker handoff descriptors");
  }

  int supervise(const fs::path& state, const fs::path& package, in_addr_t address, std::uint16_t port) {
    const fs::path service = state / ".data/cpp-gateway";
    const auto identityAtStart = package.filename().string();
    require(releasePath(service, identityAtStart) == package, "unexpected Mac gateway package root");
    if (::chdir(service.c_str()) != 0) systemFailure("enter private Mac gateway handoff state");
    const auto lock = ownerLock(".handoff.lock");
    require(fs::read_symlink("current") == target(identityAtStart), "Mac gateway launcher selected a stale package");
    struct sigaction action {};
    action.sa_handler = stop;
    (void)sigemptyset(&action.sa_mask);
    if (::sigaction(SIGTERM, &action, nullptr) != 0 || ::sigaction(SIGINT, &action, nullptr) != 0)
      systemFailure("install Mac gateway supervisor signal handlers");
    const auto listener = bindListener(address, port);
    const auto control = bindControl();
    auto identity = identityAtStart;
    Worker worker;
    try {
      // At initial launch nobody is retiring. Later handoffs bound startup
      // more tightly because new HTTP connections are already queued.
      worker = startWorker(listener.get(), state, package, initialStartMs);
      startAccepting(worker);
      while (!stopping) {
        pollfd events[] = {{control.get(), POLLIN, 0}, {worker.control.get(), POLLIN, 0}};
        const int available = ::poll(events, 2, -1);
        if (available < 0 && errno == EINTR) continue;
        if (available < 0) systemFailure("wait for Mac gateway supervisor events");
        if (events[1].revents & (POLLHUP | POLLERR)) {
          worker.reap();
          worker = startWorker(listener.get(), state, releasePath(service, identity));
          startAccepting(worker);
        } else if (events[1].revents & POLLIN) {
          char lateResponse = 0;
          if (::recv(worker.control.get(), &lateResponse, 1, 0) == 0) {
            (void)worker.reap();
            worker = startWorker(listener.get(), state, releasePath(service, identity));
            startAccepting(worker);
          }
        }
        if (!(events[0].revents & POLLIN)) continue;
        auto client = ownedDescriptor(::accept(control.get(), nullptr, nullptr));
        suppressPipeSignal(client.get());
        if (!ownerConnected(client.get())) continue;
        const auto requested = command(client.get());
        if (requested == "STATUS") {
          status(client.get(), worker, identity);
          continue;
        }
        std::istringstream arguments(requested);
        std::string operation, previous, next, extra;
        if (!(arguments >> operation >> previous >> next) || arguments >> extra || operation != "SWITCH" || previous != identity || next == previous) {
          reply(client.get(), "ERROR invalid handoff or stale release\n");
          continue;
        }
        try {
          const auto candidate = releasePath(service, next);
          require(fs::read_symlink("current") == target(identity), "Mac gateway selector differs from active worker");
          if (!drain(worker)) {
            reply(client.get(), "BUSY active Mac gateway connections did not drain\n");
            continue;
          }
          require(callerConnected(client.get()), "Mac gateway deploy ended before the old worker drained");
          worker = startWorker(listener.get(), state, candidate);
          require(callerConnected(client.get()), "Mac gateway deploy ended before candidate activation");
          select(identity, next);
          try {
            startAccepting(worker);
          } catch (...) {
            select(next, identity);
            throw;
          }
          identity = next;
          status(client.get(), worker, identity);
        } catch (const std::exception& error) {
          if (worker.pid < 0 || !worker.active) {
            worker.terminate();
            worker = startWorker(listener.get(), state, releasePath(service, identity));
            startAccepting(worker);
          }
          std::fprintf(stderr, "Mac gateway handoff failed: %s\n", error.what());
          reply(client.get(), "ERROR activation could not be completed\n");
        }
      }
      worker.terminate();
    } catch (...) {
      worker.terminate();
      (void)::unlink(controlPath);
      throw;
    }
    (void)::unlink(controlPath);
    return 0;
  }
}
