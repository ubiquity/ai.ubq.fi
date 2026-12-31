// Local-only native macOS service entrypoint.
//
// The packaged Linux gateway owns verification and confinement in
// runtime/startup.cpp. Darwin cannot run that bootstrap: it has neither the
// sealed Linux runtime closure nor Landlock/seccomp. This entrypoint keeps the
// ordinary C++ application, KV, provider, WebSocket and shutdown paths and
// replaces only the unavailable package bootstrap. The LaunchAgent runs it
// under the owner's login session with an explicit loopback/LAN listener.
#include "mac-handoff.hpp"
#include "runtime/paths.hpp"
#include "src/rt/tls_internal.hpp"
#include "uos/auth/local_admin.hpp"
#include "uos/auth/local_development_key.hpp"
#include "uos/cache/prompt_cache_warning.hpp"
#include "uos/provider/alerts.hpp"
#include "uos/kv.hpp"
#include "uos/rt/async.hpp"
#include "uos/rt/clock.hpp"
#include "uos/rt/error.hpp"
#include "uos/rt/env.hpp"
#include "uos/rt/fetch_transport.hpp"
#include "uos/rt/memory.hpp"
#include "uos/rt/process.hpp"
#include "uos/runtime/http.hpp"
#include "uos/serve.hpp"
#include "uos/storage/kv.hpp"

#include <boost/asio/posix/stream_descriptor.hpp>
#include <boost/asio/redirect_error.hpp>
#include <boost/asio/use_awaitable.hpp>

#include <sys/stat.h>
#include <unistd.h>

#include <charconv>
#include <cstdio>
#include <cstdlib>
#include <exception>
#include <filesystem>
#include <memory>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>
#include <vector>

namespace {
  namespace fs = std::filesystem;
  namespace http = uos::runtime::http;
  namespace upgrade = uos::runtime::http_upgrade;
  namespace rt = uos::rt;
  namespace asio = boost::asio;
  namespace handoff = uos::mac_handoff;

  [[noreturn]] void refuse(const std::string& reason) { throw std::runtime_error("Native macOS service refused: " + reason); }

  fs::path canonicalDirectory(const std::string& value, std::string_view label) {
    std::error_code error;
    const fs::path path = fs::canonical(value, error);
    if (error || !path.is_absolute() || !fs::is_directory(path)) refuse(std::string(label) + " is not a canonical directory: " + value);
    struct stat info {};
    if (::lstat(path.c_str(), &info) != 0 || !S_ISDIR(info.st_mode)) refuse(std::string(label) + " is unavailable: " + value);
    return path;
  }

  void requirePrivateState(const fs::path& state) {
    struct stat info {};
    if (::lstat(state.c_str(), &info) != 0 || !S_ISDIR(info.st_mode) || info.st_uid != ::getuid() || (info.st_mode & 0077) != 0)
      refuse("state root must be an owner-private directory: " + state.string());
    const fs::path data = state / ".data";
    if (::lstat(data.c_str(), &info) != 0 || !S_ISDIR(info.st_mode) || info.st_uid != ::getuid() || (info.st_mode & 0077) != 0)
      refuse("state .data must be an owner-private directory: " + data.string());
    const fs::path database = state / uos::storage::kv::BUN_KV_DATABASE_PATH;
    if (::lstat(database.c_str(), &info) != 0 || !S_ISREG(info.st_mode) || info.st_uid != ::getuid() || (info.st_mode & 0077) != 0)
      refuse("KV database must be an owner-private regular file: " + database.string());
  }

  std::uint16_t macServicePort() {
    const char* configured = std::getenv("UOS_MAC_SERVICE_TEST_PORT");
    if (!configured) return handoff::servicePort;
    const std::string_view value(configured);
    std::uint16_t port = 0;
    const auto end = value.data() + value.size();
    const auto [parsed, error] = std::from_chars(value.data(), end, port);
    if (error != std::errc{} || parsed != end || port == 0 || port == handoff::servicePort) refuse("invalid UOS_MAC_SERVICE_TEST_PORT");
    return port;
  }

  rt::Task<void> watchHandoff(asio::posix::stream_descriptor& channel, http::HttpServer server, rt::Promise<void> startup,
                              std::function<void()> shutdown, char retirementAck) {
    if (!handoff::sendByte(channel.native_handle(), handoff::ready)) {
      shutdown();
      co_return;
    }
    bool active = false;
    for (;;) {
      char operation = 0;
      boost::system::error_code error;
      auto token = asio::redirect_error(asio::use_awaitable, error);
      const auto received = co_await channel.async_read_some(asio::buffer(&operation, 1), std::move(token));
      if (error == asio::error::operation_aborted) co_return;
      if (error || received != 1) {
        shutdown();
        co_return;
      }
      if (operation == handoff::accept && !active) {
        server.resumeInheritedListener();
        active = true;
        continue;
      }
      if (operation != handoff::quiesce || !active) {
        shutdown();
        co_return;
      }
      // Startup migrations and account/analytics maintenance can write KV.
      // A retiring worker acknowledges safety only after these have settled.
      if (!startup.settled()) {
        if (handoff::sendByte(channel.native_handle(), handoff::busy)) continue;
        shutdown();
        co_return;
      }
      const auto decision = server.shutdownWhenIdle(handoff::idleDeadlineMs);
      const bool drained = co_await decision.wait();
      if (!handoff::sendByte(channel.native_handle(), drained ? retirementAck : handoff::busy)) {
        shutdown();
        co_return;
      }
      if (drained) co_return;
    }
  }

  uos::rt::Task<void> serveMac(std::string databasePath, bool inherited, char retirementAck, std::uint16_t port) {
    auto opening = uos::storage::kv::openKv(std::move(databasePath));
    std::shared_ptr<uos::rt::Kv> store = co_await std::move(opening);
    uos::kv::initializeKv(store);

    const auto heapReclamation = uos::rt::memory::startHeapReclamation();
    const auto stopHeapReclamation = uos::rt::scopeExit([heapReclamation] { uos::rt::clearInterval(heapReclamation); });
    const auto stopMaintenance = uos::serve::startMacMaintenance(store);

    rt::Reason failure;
    std::optional<uos::rt::Promise<void>> migration;
    std::optional<http::HttpServer> server;
    std::optional<rt::Promise<void>> handoffWatch;
    std::optional<asio::posix::stream_descriptor> channel;
    if (inherited) channel.emplace(rt::executor(), handoff::controlDescriptor);
    uos::rt::process::Listener signalListener;

    try {
      std::vector<std::string> noArguments;
      auto configured = uos::serve::configureLoopbackServeRuntime(noArguments);
      co_await std::move(configured);

      try {
        auto provisioning = uos::auth::local_development_key::ensureLocalDevelopmentApiKey(store);
        const auto status = co_await std::move(provisioning);
        if (status == "created") std::fprintf(stderr, "[ai.ubq.fi] Provisioned the local development API key for loopback inference.\n");
        else if (status == "revoked") std::fprintf(stderr, "[ai.ubq.fi] The local development API key is revoked; local paid-provider routing stays off.\n");
      } catch (...) {
        const auto error = std::current_exception();
        const auto message = uos::rt::errorMessage(error);
        std::fprintf(stderr, "[ai.ubq.fi] Local development key provisioning failed: %s\n", message ? message->c_str() : "unknown error");
      }

      migration.emplace(uos::serve::initializeModule().catch_(uos::rt::ignoreRejection));

      auto enablingCacheWarnings = uos::cache::prompt_cache_warning::enableForMacService(
        uos::rt::env::get("UOS_GATEWAY_CACHE_NTFY_TOPIC"), store);
      co_await std::move(enablingCacheWarnings);
      auto enablingProviderAlerts = uos::provider::alerts::enableForMacService(
        uos::rt::env::get("UOS_GATEWAY_CACHE_NTFY_TOPIC"), store);
      co_await std::move(enablingProviderAlerts);

      http::ServeHttpOptions options;
      options.hostname = std::string(port == handoff::servicePort ? "0.0.0.0" : "127.0.0.1");
      options.port = static_cast<double>(port);
      if (inherited) options.inheritedListener = handoff::listenerDescriptor;
      options.applicationChatBodyRejection = true;
      options.onListen = [port](const http::NetAddr& address) {
        if (port == handoff::servicePort) uos::auth::local_admin::configureMacLocalAdminAuthBypassForListener(http::Addr(address));
        uos::serve::application.onListen(address);
      };
      options.upgrade = [](uos::rt::Request request, upgrade::UpgradeInfo info) {
        uos::auth::local_admin::configureAdminAuthPeerForRequest(http::Addr(info.remoteAddr), request);
        return uos::serve::application.upgrade(std::move(request), std::move(info));
      };
      server.emplace(http::serveHttp(options, [](uos::rt::Request request, http::ServeHandlerInfo info) {
        uos::auth::local_admin::configureAdminAuthPeerForRequest(info.remoteAddr, request);
        return uos::serve::application.fetch(std::move(request), std::move(info));
      }));

      const auto requestShutdown = server->shutdown;
      const auto shutdown = [requestShutdown, stopMaintenance] {
        std::fprintf(stderr, "[ai.ubq.fi] Draining native C++ requests before shutdown.\n");
        (void)stopMaintenance();
        (void)requestShutdown();
      };
      signalListener = uos::rt::process::Listener(shutdown);
      uos::rt::process::once("SIGINT", signalListener);
      uos::rt::process::once("SIGTERM", signalListener);

      const auto address = co_await server->ready.wait();
      std::fprintf(stderr, "[ai.ubq.fi] Native C++ Mac service %s on http://%s:%d/\n", channel ? "prepared" : "listening", address.hostname.c_str(),
                   static_cast<int>(address.port));
      if (channel) {
        auto startup = rt::allSettled(std::vector<rt::Promise<void>>{stopMaintenance(), *migration})
                           .then([](const std::vector<rt::SettledResult<void>>&) {});
        handoffWatch.emplace(watchHandoff(*channel, *server, std::move(startup), shutdown, retirementAck));
      }
      co_await server->finished.wait();
    } catch (...) {
      failure = std::current_exception();
    }

    if (handoffWatch) {
      boost::system::error_code ignored;
      channel->cancel(ignored);
      try {
        co_await handoffWatch->wait();
      } catch (...) {
        if (!failure) failure = std::current_exception();
      }
    }

    if (signalListener) {
      uos::rt::process::removeListener("SIGINT", signalListener);
      uos::rt::process::removeListener("SIGTERM", signalListener);
    }

    if (server && failure) {
      try {
        auto stopping = server->shutdown();
        co_await stopping.wait();
      } catch (...) {}
    }

    try {
      auto stoppingMaintenance = stopMaintenance();
      co_await stoppingMaintenance.wait();
    } catch (...) {
      if (!failure) failure = std::current_exception();
    }
    if (migration) {
      try {
        co_await migration->wait();
      } catch (...) {
        if (!failure) failure = std::current_exception();
      }
    }
    try {
      auto telemetry = uos::serve::shutdownOptionalTelemetry();
      co_await std::move(telemetry);
    } catch (...) {
      if (!failure) failure = std::current_exception();
    }
    try {
      co_await uos::cache::prompt_cache_warning::closeNotifications().wait();
    } catch (...) {}
    try {
      co_await uos::provider::alerts::closeNotifications().wait();
    } catch (...) {}
    try {
      store->close();
    } catch (...) {
      if (!failure) failure = std::current_exception();
    }
    if (failure) std::rethrow_exception(failure);
  }
}

int uosMacServiceMain(int argc, char** argv) {
  try {
    if (argc != 4) refuse("usage: uos-gateway --mac-service <absolute-state-root> <absolute-package-root>");
    const fs::path state = canonicalDirectory(argv[2], "state root");
    const fs::path package = canonicalDirectory(argv[3], "package root");
    requirePrivateState(state);

    const auto executable = fs::canonical(uos::rt::process::execPath());
    const auto expected = fs::canonical(package / "bin/uos-gateway");
    if (executable != expected) refuse("executable is outside the selected package: " + executable.string());

    (void)::umask(0077);
    const std::string_view mode(argv[1]);
    const bool safeProtocol = mode == handoff::workerArgument;
    const bool inherited = safeProtocol || mode == handoff::legacyWorkerArgument;
    const auto port = macServicePort();
    const auto address = port == handoff::servicePort ? INADDR_ANY : INADDR_LOOPBACK;
    if (inherited) handoff::verifyWorkerDescriptors(address, port);
    else if (package.parent_path() == state / ".data/cpp-gateway/releases") return handoff::supervise(state, package, address, port);
    const int writerDescriptor = handoff::lockWriter(state);
    const auto releaseWriter = rt::scopeExit([writerDescriptor] { (void)::close(writerDescriptor); });
    uos::rt::process::setArgv(argc, argv);
    if (::chdir(state.c_str()) != 0) refuse("state working directory is unavailable: " + state.string());
    if (::setenv("SQLITE_TMPDIR", (state / ".data").c_str(), 1) != 0) refuse("SQLite temporary directory is unavailable");
    uos::runtime::paths::setResourceRoot(package.string());
    uos::rt::detail::tls::defaultContext();
    (void)uos::rt::installHttpClientTransport();
    uos::rt::loop().setUncaughtPolicy(uos::rt::UncaughtPolicy::report);

    auto serving = serveMac((state / uos::storage::kv::BUN_KV_DATABASE_PATH).string(), inherited,
                            safeProtocol ? handoff::safeRetirement : handoff::draining, port);
    uos::rt::blockOn(std::move(serving));
    return uos::rt::process::exitStatus();
  } catch (...) {
    const uos::rt::UncaughtError error(std::current_exception(), false);
    std::fprintf(stderr, "%s\n", error.report().c_str());
    return 1;
  }
}
