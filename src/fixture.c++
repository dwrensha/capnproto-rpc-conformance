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
  kj::Promise<void> begin(BeginContext ctx) override {
    KJ_REQUIRE(!resolver, "resolution already pending");
    auto pair = kj::newPromiseAndFulfiller<Node::Client>();
    resolver = kj::mv(pair.fulfiller);
    destination = makeNode(40);
    ctx.getResults().setPending(Node::Client(kj::mv(pair.promise)));
    ctx.getResults().setDestination(destination);
    return kj::READY_NOW;
  }
  kj::Promise<void> advance(AdvanceContext ctx) override {
    KJ_REQUIRE(resolver, "no pending resolution");
    auto current = kj::mv(resolver);
    switch (ctx.getParams().getStage()) {
      case Node::Stage::CHAIN: {
        auto pair = kj::newPromiseAndFulfiller<Node::Client>();
        resolver = kj::mv(pair.fulfiller);
        current->fulfill(Node::Client(kj::mv(pair.promise)));
        break;
      }
      case Node::Stage::FULFILL: current->fulfill(Node::Client(destination)); break;
      case Node::Stage::REJECT: current->reject(KJ_EXCEPTION(FAILED, "fixture rejection")); break;
    }
    return kj::READY_NOW;
  }
  kj::Promise<void> write(WriteContext ctx) override {
    auto params = ctx.getParams();
    auto amount = params.getAmount();
    if (!params.hasGate()) {
      sum += amount;
      return kj::READY_NOW;
    }
    return params.getGate().readRequest().send().then([this, amount](auto) { sum += amount; });
  }
  kj::Promise<void> total(TotalContext ctx) override {
    ctx.getResults().setValue(sum);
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
  uint32_t sum = 0;
  Node::Client destination = nullptr;
  kj::Own<kj::PromiseFulfiller<Node::Client>> resolver;
};

uint32_t operand(std::istringstream& fields) {
  std::string token;
  fields >> token;
  uint32_t value;
  auto end = token.data() + token.size();
  auto parsed = std::from_chars(token.data(), end, value);
  KJ_REQUIRE(parsed.ec == std::errc() && parsed.ptr == end, "expected UInt32 operand", token.c_str());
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

// The first write calls back into this gate before applying its increment.
class WriteGate final: public Node::Server {
public:
  kj::PromiseFulfillerPair<void> entered = kj::newPromiseAndFulfiller<void>();
  kj::PromiseFulfillerPair<void> open = kj::newPromiseAndFulfiller<void>();
  kj::Promise<void> read(ReadContext ctx) override {
    ctx.getResults().setValue(0);
    entered.fulfiller->fulfill();
    return kj::mv(open.promise);
  }
};

void checkStreaming(Node::Client& child, kj::WaitScope& wait) {
  auto gate = kj::heap<WriteGate>();
  auto& control = *gate;
  Node::Client callback(kj::mv(gate));
  std::vector<kj::Promise<void>> writes;
  for (uint32_t amount: {1u, 2u, 4u}) {
    auto req = child.writeRequest();
    req.setAmount(amount);
    if (amount == 1) req.setGate(callback);
    writes.push_back(req.send());
  }
  auto total = child.totalRequest().send();
  control.entered.promise.wait(wait);
  control.open.fulfiller->fulfill();
  KJ_REQUIRE(total.wait(wait).getValue() == 7, "total overtook streaming writes");
  for (auto& write: writes) write.wait(wait);
}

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
  else if (line == "caller resolve") scenario.peer = PeerMode::RESOLVE;
  else if (line == "callee finish-parent") scenario.peer = PeerMode::FINISH_PARENT;
  else if (line == "caller finish-crossing") scenario.peer = PeerMode::FINISH_CROSSING;
  else if (line == "caller tribble-resolve") scenario.peer = PeerMode::TRIBBLE_RESOLVE;
  else if (line == "caller tribble") scenario.peer = PeerMode::TRIBBLE;
  else if (line == "caller redirect") scenario.peer = PeerMode::REDIRECT;
  else if (line == "callee concurrent-calls") scenario.peer = PeerMode::CONCURRENT_CALLS;
  else if (line == "caller no-finish") scenario.peer = PeerMode::NO_FINISH;
  else if (line == "caller exception-types") scenario.peer = PeerMode::EXCEPTION_TYPES;
  else if (line == "caller abort") scenario.peer = PeerMode::ABORT;
  else if (line == "caller callback-aliases") scenario.peer = PeerMode::CALLBACK_ALIASES;
  else if (line == "callee unknown-interface") scenario.peer = PeerMode::UNKNOWN_INTERFACE;
  else if (line == "callee unimplemented-message") scenario.peer = PeerMode::UNIMPLEMENTED_MESSAGE;
  else if (line == "callee cap-descriptors") scenario.peer = PeerMode::CAP_DESCRIPTORS;
  else if (line == "callee encoding") scenario.peer = PeerMode::ENCODING;
  else if (line == "callee release-params") scenario.peer = PeerMode::RELEASE_PARAMS;
  else if (line == "callee cancel-callback") scenario.peer = PeerMode::CANCEL_CALLBACK;
  else if (line == "callee disconnect-callback") scenario.peer = PeerMode::DISCONNECT_CALLBACK;
  else if (line == "callee disembargo") scenario.peer = PeerMode::DISEMBARGO;
  else if (line == "callee resolve-export") scenario.peer = PeerMode::RESOLVE_EXPORT;
  else if (line == "callee release-promise") scenario.peer = PeerMode::RELEASE_PROMISE;
  else if (line == "callee redirect") scenario.peer = PeerMode::TAKE_FROM_OTHER;
  else if (line == "callee redirect-exception") scenario.peer = PeerMode::REDIRECT_EXCEPTION;
  else if (line == "proxy disembargo") scenario.peer = PeerMode::PROXY_DISEMBARGO;
  else if (line == "proxy disembargo-promise") scenario.peer = PeerMode::PROXY_DISEMBARGO_PROMISE;
  else if (line == "proxy disembargo-finish") scenario.peer = PeerMode::PROXY_DISEMBARGO_FINISH;
  else throw std::runtime_error("unknown case header in " + std::string(path));
  size_t slots = 1;
  while (std::getline(input, line)) {
    std::istringstream fields(line);
    std::string op, extra;
    fields >> op;
    auto slot = [&]() {
      auto index = operand(fields);
      KJ_REQUIRE(index < slots, "unknown slot", index, line.c_str());
      return index;
    };
    Step step;
    if (op == "sync") step = {Operation::SYNC};
    else if (op == "begin") {
      step = {Operation::BEGIN, slot()};
      slots += 2;
    } else if (op == "advance") {
      auto source = slot();
      std::string stage;
      fields >> stage;
      Node::Stage val;
      if (stage == "chain") val = Node::Stage::CHAIN;
      else if (stage == "fulfill") val = Node::Stage::FULFILL;
      else if (stage == "reject") val = Node::Stage::REJECT;
      else throw std::runtime_error("unknown resolution stage: " + stage);
      step = {Operation::ADVANCE, source, static_cast<uint32_t>(val)};
    } else if (op == "stream-batch") {
      KJ_REQUIRE(scenario.peer == PeerMode::CLIENT, "stream-batch requires a callee case");
      step = {Operation::STREAM_BATCH, slot()};
    }
    else if (op == "local") step = {Operation::LOCAL, 0, operand(fields)};
    else if (op == "await") step = {Operation::AWAIT, slot()};
    else if (op == "unknown" || op == "unknown-child") {
      KJ_REQUIRE(scenario.peer == PeerMode::CLIENT, "expected a plain callee case", op.c_str());
      step = {op == "unknown" ? Operation::UNKNOWN : Operation::UNKNOWN_CHILD, slot()};
    }
    else if (op == "reject") step = {Operation::REJECT, slot()};
    else if (op == "read") step = {Operation::READ, slot(), operand(fields)};
    else if (op == "next") step = {Operation::NEXT, slot(), operand(fields)};
    else if (op == "reflect-echo") step = {Operation::REFLECT_ECHO, slot()};
    else if (op == "echo-next") step = {Operation::ECHO_NEXT, slot(), slot(), operand(fields)};
    else if (op == "discard-echo") step = {Operation::DISCARD_ECHO, slot(), slot()};
    else if (op == "echo") step = {Operation::ECHO, slot(), slot()};
    else if (op == "invoke") step = {Operation::INVOKE, slot(), slot(), operand(fields)};
    else if (op == "branch") {
      step = {Operation::BRANCH, slot(), operand(fields)};
      KJ_REQUIRE(step.arg <= 255, "expected UInt8 digit", line.c_str());
    } else {
      throw std::runtime_error("unknown case instruction: " + line);
    }
    KJ_REQUIRE(!(fields >> extra), "unexpected operand", line.c_str());
    if (op == "branch" || op == "echo" || op == "local" || op == "reflect-echo" || op == "unknown-child") ++slots;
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
      case Operation::BEGIN: {
        auto response = node.beginRequest().send().wait(wait);
        slots.push_back({response.getPending(), {}});
        slots.push_back({response.getDestination(), {}});
        break;
      }
      case Operation::ADVANCE: {
        auto request = node.advanceRequest();
        request.setStage(static_cast<Node::Stage>(step.arg));
        request.send().wait(wait);
        break;
      }
      case Operation::STREAM_BATCH: checkStreaming(node, wait); break;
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
      case Operation::REFLECT_ECHO: {
        auto pending = kj::newPromiseAndFulfiller<Node::Client>();
        auto request = node.echoRequest();
        request.setNode(Node::Client(kj::mv(pending.promise)));
        auto echo = request.send();
        KJ_REQUIRE(slots[0].node.readRequest().send().wait(wait).getValue() == 0);
        pending.fulfiller->fulfill(Node::Client(node));
        slots.push_back({echo.getNode(), echo.ignoreResult()});
        break;
      }
      case Operation::ECHO_NEXT: {
        auto req = node.echoRequest();
        req.setNode(slots.at(step.arg).node);
        auto echo = req.send();
        auto early = echo.getNode().nextRequest().send();
        auto returned = echo.wait(wait).getNode();
        checkValue(kj::mv(early), step.expected, step.source).wait(wait);
        checkValue(returned.nextRequest().send(), step.expected + 1u, step.source).wait(wait);
        break;
      }
      case Operation::DISCARD_ECHO: {
        auto req = node.echoRequest();
        req.setNode(slots.at(step.arg).node);
        auto pending = req.send();
        // The root read is acknowledged once the peer has prepared the echo Return.
        KJ_REQUIRE(slots[0].node.readRequest().send().wait(wait).getValue() == 0);
        break;  // Drop both the answer and its pipeline.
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

void runProxy(kj::AsyncIoStream& front, kj::AsyncIoStream& back, kj::WaitScope& wait) {
  capnp::TwoPartyClient client(back);
  capnp::TwoPartyServer server(client.bootstrap());
  server.accept(front).wait(wait);
}
