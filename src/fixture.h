#pragma once
#include "schema/conformance.capnp.h"
#include <kj/async-io.h>
#include <string>
#include <vector>

enum class Operation { BRANCH, READ, REJECT, SYNC, LOCAL, ECHO, NEXT, INVOKE, AWAIT };
struct Step {
  Operation op;
  uint32_t source = 0;
  uint32_t arg = 0;
  uint32_t expected = 0;
};
struct Scenario {
  std::string role;
  bool loopbackGate = false;
  std::vector<Step> steps;
};

Scenario loadScenario(const char* path);
Node::Client makeNode(uint32_t value);
void runClient(const Scenario& scenario, kj::AsyncIoStream& stream, kj::WaitScope& wait);
void runServer(kj::AsyncIoStream& stream, kj::WaitScope& wait);
void runLoopbackServer(kj::AsyncIoStream& stream, kj::WaitScope& wait);
