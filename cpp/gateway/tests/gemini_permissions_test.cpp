// Links: src/runtime/permissions_linux.cpp
#include "uos/runtime/permissions_linux.hpp"
#include "uos/provider/gemini.hpp"
#include "uos/rt/crypto.hpp"
#include "uos/rt/env.hpp"
#include "uos/rt/fs.hpp"
#include "uos/rt/process.hpp"
#include "uos/rt/test_async.hpp"

#include <algorithm>
#include <cerrno>
#include <filesystem>
#include <stdexcept>

#if defined(__linux__) && defined(__aarch64__)
#include <fcntl.h>
#include <spawn.h>
#include <sys/wait.h>
#include <unistd.h>

namespace fs = std::filesystem;
namespace rt = uos::rt;
using namespace uos::runtime::permissions_linux;

namespace {
  struct Fixture {
    std::string root = rt::fs::mkdtempSync(rt::os::tmpdir() + "/uos-gemini-permission-");
    std::string package = root + "/package";
    std::string state = root + "/state";
    std::string data = state + "/.data";
    std::string home = root + "/home";
    std::string cliState = home + "/.gemini/antigravity-cli";
    std::string credential = cliState + "/antigravity-oauth-token";

    Fixture() {
      for (const auto& dir : {package, home, cliState}) rt::fs::mkdirSync(dir, {.recursive = true, .mode = 0700});
      rt::fs::writeFileSync(credential, "{}", {.flag = "wx", .mode = 0600});
    }
    ~Fixture() { rt::fs::rmSync(root, {.recursive = true, .force = true}); }
  };

  void require(bool condition, const char* message) {
    if (!condition) throw std::runtime_error(message);
  }

  rt::Task<int> spawnAndWait(const std::string& file, std::function<void()> confine = {}) {
    std::vector<std::string> args{file};
    rt::process::SpawnOptions options{.env = std::vector<std::pair<std::string, std::string>>{}, .confine = std::move(confine)};
    const auto child = rt::process::spawn(std::move(args), std::move(options));
    const auto done = child.exited();
    co_return co_await done.wait();
  }
}
#endif

TEST("shared auth follower mode overrides the Gemini opt-in") {
#if defined(__linux__) && defined(__aarch64__)
  const Fixture fixture;
  const rt::env::ScopedEnvironment environment{{"HOME", fixture.home}, {"UOS_GATEWAY_ENABLE_ANTIGRAVITY", "1"}};
  ASSERT(uos::provider::gemini::geminiCliConfigured());
  const rt::env::ScopedOverride follower{{"UOS_GATEWAY_UPSTREAM_AUTH_FOLLOWER", "1"}};
  EXPECT(!uos::provider::gemini::geminiOperatorOptIn());
  EXPECT(!uos::provider::gemini::geminiCliConfigured());
  const auto profiles = gatewayLinuxPermissions(fixture.package, fixture.state);
  EXPECT(!profiles.antigravity);
  EXPECT(!profiles.gateway.allowChildProcess);
  EXPECT(profiles.gateway.execute.empty());
  EXPECT_EQ(profiles.gateway.write, std::vector<std::string>{fixture.data});
#endif
}

TEST("Gemini leaves the disabled gateway grants and ARM64 filter byte identical") {
#if defined(__linux__) && defined(__aarch64__)
  const Fixture fixture;
  rt::env::ScopedEnvironment environment{{"HOME", fixture.home}};
  std::vector<std::string> read{fixture.package, fixture.state};
  for (const auto* path : {"/usr/lib", "/etc/ssl", "/etc/resolv.conf", "/etc/hosts", "/etc/nsswitch.conf", "/etc/localtime", "/dev/null",
                           "/dev/urandom", "/dev/random", "/proc/self"}) {
    if (fs::exists(path)) read.push_back(fs::canonical(path).string());
  }
  const std::vector<std::string> write{fixture.data};
  const std::optional<std::vector<std::string>> immutable{std::vector<std::string>{fixture.package}};
  const std::optional<std::string> settings[] = {std::nullopt, "0", "true", "01", "1 "};
  for (const auto& setting : settings) {
    rt::env::ScopedOverride flag{{"UOS_GATEWAY_ENABLE_ANTIGRAVITY", setting}};
    const auto profiles = gatewayLinuxPermissions(fixture.package, fixture.state);
    EXPECT(!profiles.antigravity);
    EXPECT_EQ(profiles.gateway.read, read);
    EXPECT_EQ(profiles.gateway.write, write);
    EXPECT_EQ(profiles.gateway.immutable, immutable);
    EXPECT(!profiles.gateway.allowReducedConfinement);
    EXPECT(profiles.gateway.execute.empty());
    EXPECT(!profiles.gateway.allowChildProcess);
    const auto filter = detail::seccompProcessFilter(profiles.gateway.allowChildProcess);
    const auto bytes = std::span(reinterpret_cast<const std::uint8_t*>(filter.data()), filter.size() * sizeof(sock_filter));
    EXPECT_EQ(bytes.size(), std::size_t(408));
    EXPECT_EQ(rt::crypto::createHash("sha256").update(bytes).digest("hex"),
      "6536d38a3e616f3fe229a8cef632c6cda5c15b3aff6caf75de2d7c527b1dd552");
  }
#endif
}

TEST("the Gemini opt-in grants the credential and still denies child processes") {
#if defined(__linux__) && defined(__aarch64__)
  const Fixture fixture;
  rt::env::ScopedEnvironment environment{{"HOME", fixture.home}, {"UOS_GATEWAY_ENABLE_ANTIGRAVITY", "1"}};
  const auto profiles = gatewayLinuxPermissions(fixture.package, fixture.state);
  ASSERT(profiles.antigravity.has_value());
  const std::string credential = fs::canonical(fixture.credential).string();
  const std::string directory = fs::canonical(fixture.cliState).string();
  EXPECT_EQ(profiles.antigravity->read, (std::vector<std::string>{credential, directory}));
  EXPECT_EQ(profiles.antigravity->write, (std::vector<std::string>{credential, directory}));
  EXPECT(profiles.antigravity->execute.empty());
  EXPECT(!profiles.antigravity->allowChildProcess);
  EXPECT(std::find(profiles.gateway.write.begin(), profiles.gateway.write.end(), fixture.data) != profiles.gateway.write.end());
  EXPECT(std::find(profiles.gateway.write.begin(), profiles.gateway.write.end(), credential) != profiles.gateway.write.end());
  EXPECT(profiles.gateway.execute.empty());
  EXPECT(!profiles.gateway.allowChildProcess);

  std::fflush(nullptr);
  const pid_t child = ::fork();
  ASSERT(child >= 0);
  if (child == 0) {
    try {
      const auto receipt = applyLinuxPermissions(profiles.gateway);
      require(receipt.processThreadSync && receipt.filesystemThreadSync, "Missing opt-in confinement receipt");
      pid_t unexpected = -1;
      char* args[] = {const_cast<char*>("/bin/true"), nullptr};
      char* environmentList[] = {nullptr};
      const int spawnStatus = ::posix_spawn(&unexpected, args[0], nullptr, nullptr, args, environmentList);
      if (spawnStatus == 0) ::waitpid(unexpected, nullptr, 0);
      require(spawnStatus == EACCES || spawnStatus == EPERM, "The gateway retained process creation");
    } catch (const std::exception& error) {
      std::fprintf(stderr, "%s\n", error.what());
      ::_exit(1);
    }
    ::_exit(0);
  }
  int status = 0;
  ASSERT(::waitpid(child, &status, 0) == child);
  ASSERT(WIFEXITED(status));
  EXPECT_EQ(WEXITSTATUS(status), 0);
#endif
}

TEST("executable grants require an explicit child-process opt-in") {
#if defined(__linux__) && defined(__aarch64__)
  const Fixture fixture;
  LinuxPermissions permissions;
  permissions.execute = {"/usr/bin/true"};
  bool rejected = false;
  try {
    static_cast<void>(applyLinuxPermissions(permissions));
  } catch (const rt::TypeError&) {
    rejected = true;
  }
  EXPECT(rejected);
#endif
}
