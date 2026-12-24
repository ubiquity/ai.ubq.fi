#pragma once

#include <cstdint>
#include <filesystem>
#include <netinet/in.h>
#include <string_view>

namespace uos::mac_handoff {
  constexpr int listenerDescriptor = 3;
  constexpr int controlDescriptor = 4;
  constexpr std::uint16_t servicePort = 7999;
  constexpr int idleDeadlineMs = 30'000;
  constexpr char ready = 'R';
  constexpr char accept = 'A';
  constexpr char quiesce = 'Q';
  constexpr char busy = 'B';
  constexpr char draining = 'D';
  constexpr char safeRetirement = 'S';
  constexpr std::string_view workerArgument = "--mac-service-worker-v2";
  constexpr std::string_view legacyWorkerArgument = "--mac-service-worker";

  int supervise(const std::filesystem::path& state, const std::filesystem::path& package,
                in_addr_t address = INADDR_ANY, std::uint16_t port = servicePort);
  int lockWriter(const std::filesystem::path& state);
  void verifyWorkerDescriptors(in_addr_t expectedAddress = INADDR_ANY, std::uint16_t expectedPort = servicePort);
  bool sendByte(int descriptor, char message) noexcept;
}
