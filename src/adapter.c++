#include "fixture.h"
#include <iostream>
#include <stdexcept>

int main(int argc, char** argv) {
  try {
    auto io = kj::setupAsyncIo();
    auto stream = io.lowLevelProvider->wrapSocketFd(0);
    if (argc == 2 && std::string(argv[1]) == "server") {
      runServer(*stream, io.waitScope);
    } else if (argc == 3 && std::string(argv[1]) == "client") {
      runClient(loadScenario(argv[2]), *stream, io.waitScope);
    } else if (argc == 2 && std::string(argv[1]) == "proxy") {
      auto back = io.lowLevelProvider->wrapSocketFd(3);
      runProxy(*stream, *back, io.waitScope);
    } else {
      throw std::runtime_error("usage: cpp-adapter server | proxy | client CASE");
    }
    return 0;
  } catch (const std::exception& e) {
    std::cerr << e.what() << '\n';
    return 1;
  }
}
