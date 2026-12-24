#include "mac-handoff.hpp"
#include <cstdio>
#include <string_view>

int uosGatewayMain(int argc, char** argv);
int uosMacServiceMain(int argc, char** argv);

int main(int argc, char** argv) {
  if (argc == 2 && std::string_view(argv[1]) == "--version") {
    return std::puts("uos-gateway " UOS_PACKAGE_GIT_COMMIT) < 0 ? 1 : 0;
  }
  if (argc >= 2 && (std::string_view(argv[1]) == "--mac-service" || std::string_view(argv[1]) == uos::mac_handoff::legacyWorkerArgument ||
                    std::string_view(argv[1]) == uos::mac_handoff::workerArgument))
    return uosMacServiceMain(argc, argv);
  return uosGatewayMain(argc, argv);
}
