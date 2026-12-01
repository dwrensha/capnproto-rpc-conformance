#include "fixture.h"
#include <capnp/rpc.capnp.h>
#include <capnp/serialize.h>
#include <kj/debug.h>
#include <algorithm>
#include <cerrno>
#include <iostream>
#include <optional>
#include <system_error>
#include <unistd.h>

namespace {
using capnp::rpc::Message;
using capnp::rpc::MessageTarget;
using capnp::rpc::Payload;

template <typename Fill>
void sendResults(uint32_t question, Fill fill) {
  capnp::MallocMessageBuilder message;
  auto reply = message.initRoot<Message>().initReturn();
  reply.setAnswerId(question);
  fill(reply.initResults());
  capnp::writeMessageToFd(STDOUT_FILENO, message);
}

void returnNode(uint32_t question, uint32_t exportId, bool bootstrap) {
  sendResults(question, [&](Payload::Builder payload) {
    // A real interface pointer in content indexes the first descriptor in this payload.
    capnp::BuilderCapabilityTable caps;
    auto content = caps.imbue(payload.getContent());
    Node::Client placeholder(kj::heap<Node::Server>());
    if (bootstrap) content.setAs<Node>(placeholder);
    else content.initAs<Node::BranchResults>().setChild(placeholder);
    payload.initCapTable(1)[0].setSenderHosted(exportId);
  });
}

void checkTarget(MessageTarget::Reader target, uint32_t parent, bool root) {
  if (root && target.isImportedCap()) {
    KJ_REQUIRE(target.getImportedCap() == 0, "expected bootstrap export");
    return;
  }
  KJ_REQUIRE(target.isPromisedAnswer(), "wrong call target: expected a promised result");
  auto answer = target.getPromisedAnswer();
  KJ_REQUIRE(answer.getQuestionId() == parent, "wrong call target: unexpected parent question", parent);
  unsigned fields = 0;
  for (auto op: answer.getTransform()) {
    if (op.isNoop()) continue;
    KJ_REQUIRE(op.isGetPointerField() && op.getGetPointerField() == 0,
               "expected child field in promised-answer path");
    ++fields;
  }
  KJ_REQUIRE(fields == (root ? 0u : 1u), "wrong promised-answer path");
}

void runGatedChain(const Scenario& scenario) {
  // The caller profile currently defines one unbranched chain and a terminal read.
  KJ_REQUIRE(!scenario.steps.empty());
  for (size_t i = 0; i < scenario.steps.size(); ++i) {
    auto step = scenario.steps[i];
    auto expected = i + 1 == scenario.steps.size() ? Operation::READ : Operation::BRANCH;
    KJ_REQUIRE(step.source == i && step.op == expected, "unsupported gated-chain case");
  }
  std::optional<uint32_t> bootstrap;
  std::vector<uint32_t> branches;
  uint32_t value = 0;
  for (;;) {
    capnp::StreamFdMessageReader incoming(STDIN_FILENO);
    auto message = incoming.getRoot<Message>();
    if (message.isBootstrap()) {
      KJ_REQUIRE(!bootstrap, "duplicate bootstrap in chain scenario");
      bootstrap = message.getBootstrap().getQuestionId();
      returnNode(*bootstrap, 0, true);
      continue;
    }
    if (message.isFinish() || message.isRelease()) continue;
    KJ_REQUIRE(message.isCall() && bootstrap.has_value(), "expected a call after bootstrap",
               static_cast<unsigned>(message.which()));
    auto call = message.getCall();
    KJ_REQUIRE(std::find(branches.begin(), branches.end(), call.getQuestionId()) == branches.end(),
               "question ID already in use", call.getQuestionId());
    auto step = scenario.steps.at(branches.size());
    auto parent = branches.empty() ? *bootstrap : branches.back();
    checkTarget(call.getTarget(), parent, branches.empty());
    KJ_REQUIRE(call.getInterfaceId() == capnp::typeId<Node>(), "wrong interface");
    KJ_REQUIRE(call.getSendResultsTo().isCaller(), "expected results sent to caller");
    if (step.op == Operation::BRANCH) {
      KJ_REQUIRE(call.getMethodId() == 0, "expected branch");
      auto digit = call.getParams().getContent().getAs<Node::BranchParams>().getDigit();
      KJ_REQUIRE(digit == step.arg && digit != 255, "wrong digit", digit, step.arg);
      KJ_REQUIRE(!call.getNoPromisePipelining(), "dependent call requires pipelining");
      value = value * 10u + digit;
      branches.push_back(call.getQuestionId());
      std::cerr << "Holding branch question " << branches.back()
                << ", waiting for dependent call\n";
      continue;
    }
    KJ_REQUIRE(call.getMethodId() == 1 && value == step.arg, "expected terminal read");
    // Only now may any branch result cross the wire.
    for (size_t i = 0; i < branches.size(); ++i) {
      returnNode(branches[i], static_cast<uint32_t>(i + 1), false);
    }
    sendResults(call.getQuestionId(), [value](Payload::Builder payload) {
      payload.getContent().initAs<Node::ReadResults>().setValue(value);
    });
    break;
  }
  // Keep the transport alive until the adapter has consumed and checked its replies.
  char buffer[1024];
  for (;;) {
    auto count = read(STDIN_FILENO, buffer, sizeof(buffer));
    if (count == 0) break;
    if (count < 0 && errno != EINTR) throw std::system_error(errno, std::generic_category());
  }
}
}  // namespace

int main(int argc, char** argv) {
  try {
    KJ_REQUIRE(argc == 2, "usage: conformance-peer CASE");
    auto scenario = loadScenario(argv[1]);
    auto io = kj::setupAsyncIo();
    if (scenario.loopbackGate) {
      auto stream = io.lowLevelProvider->wrapSocketFd(STDIN_FILENO);
      runLoopbackServer(*stream, io.waitScope);
    } else if (scenario.role == "caller") {
      runGatedChain(scenario);
    } else {
      auto stream = io.lowLevelProvider->wrapSocketFd(STDIN_FILENO);
      runClient(scenario, *stream, io.waitScope);
    }
    return 0;
  } catch (const std::exception& e) {
    std::cerr << e.what() << '\n';
    return 1;
  }
}
