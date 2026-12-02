#include "fixture.h"
#include <capnp/rpc-twoparty.h>
#include <kj/debug.h>
#include <charconv>
#include <fstream>
#include <optional>
#include <sstream>
#include <stdexcept>

namespace {
class NodeImpl final: public Node::Server {
public:
  explicit NodeImpl(uint32_t value): value(value), counter(value) {}
  kj::Promise<void> branch(BranchContext ctx) override {
    auto digit = ctx.getParams().getDigit();
    if (digit != 255) ctx.getResults().setChild(makeNode(value * 10u + digit));
    return kj::READY_NOW;
  }
  kj::Promise<void> read(ReadContext ctx) override {
    ctx.getResults().setValue(value);
    return kj::READY_NOW;
  }
  kj::Promise<void> next(NextContext ctx) override {
    ctx.getResults().setValue(counter++);
    return kj::READY_NOW;
  }
  kj::Promise<void> echo(EchoContext ctx) override {
    ctx.getResults().setNode(ctx.getParams().getNode());
    return kj::READY_NOW;
  }
  kj::Promise<void> invoke(InvokeContext ctx) override {
    auto call = ctx.getParams().getNode().nextRequest().send();
    return call.then([ctx = kj::mv(ctx)](auto response) mutable {
      ctx.getResults().setValue(response.getValue());
    });
  }
private:
  uint32_t value;
  uint32_t counter;
};

uint32_t operand(std::istringstream& fields) {
  std::string token;
  fields >> token;
  uint32_t value;
  auto end = token.data() + token.size();
  auto parsed = std::from_chars(token.data(), end, value);
  KJ_REQUIRE(parsed.ec == std::errc() && parsed.ptr == end, "expected UInt32 operand", token);
  return value;
}

struct Slot {
  Node::Client node;
  std::optional<kj::Promise<void>> answer;

  void await(kj::WaitScope& wait) {
    if (answer) {
      answer->wait(wait);
      answer.reset();
    }
  }
};

template <typename Response>
kj::Promise<void> checkValue(Response promise, uint32_t expected, uint32_t slot) {
  return promise.then([expected, slot](auto response) {
    KJ_REQUIRE(response.getValue() == expected, "unexpected result", slot,
               response.getValue(), expected);
  });
}
}  // namespace

Node::Client makeNode(uint32_t value) {
  return kj::heap<NodeImpl>(value);
}

Scenario loadScenario(const char* path) {
  std::ifstream input(path);
  Scenario scenario;
  std::string line;
  std::getline(input, line);
  if (line == "callee") scenario.peer = PeerMode::CLIENT;
  else if (line == "caller") scenario.peer = PeerMode::GATED_CHAIN;
  else if (line == "caller loopback") scenario.peer = PeerMode::LOOPBACK;
  else if (line == "caller reverse") scenario.peer = PeerMode::REVERSE_RETURNS;
  else if (line == "callee reuse") scenario.peer = PeerMode::REUSE_QUESTIONS;
  else if (line == "caller disconnect") scenario.peer = PeerMode::DISCONNECT;
  else if (line == "callee release") scenario.peer = PeerMode::RELEASE_ALIASES;
  else throw std::runtime_error("unknown case header in " + std::string(path));
  size_t slots = 1;
  while (std::getline(input, line)) {
    std::istringstream fields(line);
    std::string op, extra;
    fields >> op;
    auto slot = [&]() {
      auto index = operand(fields);
      KJ_REQUIRE(index < slots, "unknown slot", index, line);
      return index;
    };
    Step step;
    if (op == "sync") step = {Operation::SYNC};
    else if (op == "local") step = {Operation::LOCAL, 0, operand(fields)};
    else if (op == "await") step = {Operation::AWAIT, slot()};
    else if (op == "unknown" || op == "unknown-child") {
      KJ_REQUIRE(scenario.peer == PeerMode::CLIENT, "expected a plain callee case", op);
      step = {op == "unknown" ? Operation::UNKNOWN : Operation::UNKNOWN_CHILD, slot()};
    }
    else if (op == "reject") step = {Operation::REJECT, slot()};
    else if (op == "read") step = {Operation::READ, slot(), operand(fields)};
    else if (op == "next") step = {Operation::NEXT, slot(), operand(fields)};
    else if (op == "echo") step = {Operation::ECHO, slot(), slot()};
    else if (op == "invoke") step = {Operation::INVOKE, slot(), slot(), operand(fields)};
    else if (op == "branch") {
      step = {Operation::BRANCH, slot(), operand(fields)};
      KJ_REQUIRE(step.arg <= 255, "expected UInt8 digit", line);
    } else {
      throw std::runtime_error("unknown case instruction: " + line);
    }
    KJ_REQUIRE(!(fields >> extra), "unexpected operand", line);
    if (op == "branch" || op == "echo" || op == "local" || op == "unknown-child") ++slots;
    scenario.steps.push_back(step);
  }
  return scenario;
}

void runClient(const Scenario& scenario, kj::AsyncIoStream& stream, kj::WaitScope& wait) {
  capnp::TwoPartyClient rpc(stream);
  std::vector<Slot> slots;
  slots.push_back({rpc.bootstrap().castAs<Node>(), {}});
  std::vector<kj::Promise<void>> checks;
  auto sync = [&]() {
    for (auto& check: checks) check.wait(wait);
    for (auto& slot: slots) slot.await(wait);
    checks.clear();
  };
  for (auto step: scenario.steps) {
    auto& node = slots.at(step.source).node;
    switch (step.op) {
      case Operation::SYNC: sync(); break;
      case Operation::AWAIT: slots.at(step.source).await(wait); break;
      case Operation::LOCAL: slots.push_back({makeNode(step.arg), {}}); break;
      case Operation::BRANCH: {
        auto req = node.branchRequest();
        req.setDigit(step.arg);
        auto promise = req.send();
        slots.push_back({promise.getChild(), promise.ignoreResult()});
        break;
      }
      case Operation::ECHO: {
        auto req = node.echoRequest();
        req.setNode(slots.at(step.arg).node);
        auto promise = req.send();
        slots.push_back({promise.getNode(), promise.ignoreResult()});
        break;
      }
      case Operation::UNKNOWN:
      case Operation::UNKNOWN_CHILD: {
        // Simulate a newer client calling an ordinal absent from this fixture.
        auto promise = node.typelessRequest(capnp::typeId<Node>(), 0xffff, nullptr, {}).send();
        if (step.op == Operation::UNKNOWN_CHILD) {
          slots.push_back({Node::Client(promise.getPointerField(0).asCap()), {}});
        }
        checks.push_back(promise.then(
            [](auto) { KJ_FAIL_REQUIRE("unknown method unexpectedly succeeded"); },
            [](kj::Exception&& error) {
              KJ_REQUIRE(error.getType() == kj::Exception::Type::UNIMPLEMENTED,
                         "expected an unimplemented-method exception", error);
            }));
        break;
      }
      case Operation::READ:
        checks.push_back(checkValue(node.readRequest().send(), step.arg, step.source));
        break;
      case Operation::REJECT:
        checks.push_back(node.readRequest().send().then([step](auto) {
          KJ_FAIL_REQUIRE("read unexpectedly succeeded", step.source);
        }, [](kj::Exception&&) {}));
        break;
      case Operation::NEXT:
        checks.push_back(checkValue(node.nextRequest().send(), step.arg, step.source));
        break;
      case Operation::INVOKE: {
        auto req = node.invokeRequest();
        req.setNode(slots.at(step.arg).node);
        checks.push_back(checkValue(req.send(), step.expected, step.source));
        break;
      }
    }
  }
  sync();
}

void runServer(kj::AsyncIoStream& stream, kj::WaitScope& wait) {
  capnp::TwoPartyServer server(makeNode(0));
  server.accept(stream).wait(wait);
}
