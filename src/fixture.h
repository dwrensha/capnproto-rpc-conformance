#pragma once
#include "schema/conformance.capnp.h"
#include <kj/async-io.h>
#include <string>
#include <vector>

enum class Operation { BRANCH, READ, REJECT, SYNC };
struct Step {
  Operation op;
  unsigned source;
  uint32_t arg;
};
struct Scenario {
  std::string role;
  std::vector<Step> steps;
};

Scenario loadScenario(const char* path);
void runClient(const Scenario& scenario, kj::AsyncIoStream& stream, kj::WaitScope& wait);
void runServer(kj::AsyncIoStream& stream, kj::WaitScope& wait);
