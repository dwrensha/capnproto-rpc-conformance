#include "fixture.h"
#include <capnp/rpc.capnp.h>
#include <capnp/serialize.h>
#include <kj/debug.h>
#include <algorithm>
#include <cerrno>
#include <iostream>
#include <optional>
#include <system_error>
#include <sys/socket.h>
#include <unistd.h>

namespace {
using capnp::rpc::Message;
using capnp::rpc::MessageTarget;
using capnp::rpc::Payload;

template <typename Fill>
void sendMessage(Fill fill) {
  capnp::MallocMessageBuilder message;
  fill(message.initRoot<Message>());
  capnp::writeMessageToFd(STDOUT_FILENO, message);
}

template <typename Fill>
void sendResults(uint32_t question, Fill fill) {
  sendMessage([&](Message::Builder message) {
    auto reply = message.initReturn();
    reply.setAnswerId(question);
    fill(reply.initResults());
  });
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

// Handle bootstrap and lifetime messages while waiting for the next application call.
kj::Own<capnp::StreamFdMessageReader> receiveCall(std::optional<uint32_t>& bootstrap) {
  for (;;) {
    auto incoming = kj::heap<capnp::StreamFdMessageReader>(STDIN_FILENO);
    auto message = incoming->getRoot<Message>();
    if (message.isBootstrap()) {
      KJ_REQUIRE(!bootstrap, "duplicate bootstrap");
      bootstrap = message.getBootstrap().getQuestionId();
      returnNode(*bootstrap, 0, true);
      continue;
    }
    if (message.isFinish() || message.isRelease()) continue;
    KJ_REQUIRE(message.isCall() && bootstrap.has_value(), "expected a call after bootstrap",
               static_cast<unsigned>(message.which()));
    auto call = message.getCall();
    KJ_REQUIRE(call.getInterfaceId() == capnp::typeId<Node>(), "wrong interface");
    KJ_REQUIRE(call.getSendResultsTo().isCaller(), "expected results sent to caller");
    return incoming;
  }
}

void runGatedChain(const Scenario& scenario) {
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
    auto incoming = receiveCall(bootstrap);
    auto call = incoming->getRoot<Message>().getCall();
    KJ_REQUIRE(std::find(branches.begin(), branches.end(), call.getQuestionId()) == branches.end(),
               "question ID already in use", call.getQuestionId());
    auto step = scenario.steps.at(branches.size());
    auto parent = branches.empty() ? *bootstrap : branches.back();
    checkTarget(call.getTarget(), parent, branches.empty());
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
}

// Hold a whole batch before answering any call. Compute counter values at
// delivery time, then pair each outcome with its original wire question ID.
void runReverseReturns(const Scenario& scenario) {
  struct Pending {
    uint32_t question;
    Operation op;
    uint32_t value;
  };
  std::vector<Pending> pending;
  std::optional<uint32_t> bootstrap;
  uint32_t counter = 0;
  auto reply = [&]() {
    while (!pending.empty()) {
      auto result = pending.back();
      pending.pop_back();
      std::cerr << "Returning question " << result.question << '\n';
      if (result.op == Operation::REJECT) {
        sendMessage([&](Message::Builder message) {
          auto ret = message.initReturn();
          ret.setAnswerId(result.question);
          auto error = ret.initException();
          error.setType(capnp::rpc::Exception::Type::FAILED);
          error.setReason("scripted read failure");
        });
      } else {
        sendResults(result.question, [&](Payload::Builder payload) {
          if (result.op == Operation::NEXT) {
            payload.getContent().initAs<Node::NextResults>().setValue(result.value);
          } else {
            payload.getContent().initAs<Node::ReadResults>().setValue(result.value);
          }
        });
      }
    }
  };
  for (auto step: scenario.steps) {
    if (step.op == Operation::SYNC) {
      reply();
      continue;
    }
    KJ_REQUIRE(step.source == 0 && (step.op == Operation::READ || step.op == Operation::NEXT ||
               step.op == Operation::REJECT), "unsupported reverse-return instruction");
    auto incoming = receiveCall(bootstrap);
    auto call = incoming->getRoot<Message>().getCall();
    checkTarget(call.getTarget(), *bootstrap, true);
    KJ_REQUIRE(call.getMethodId() == (step.op == Operation::NEXT ? 2 : 1), "wrong method");
    auto question = call.getQuestionId();
    for (const auto& active: pending) {
      KJ_REQUIRE(active.question != question, "question ID in use", question);
    }
    uint32_t value = step.op == Operation::NEXT ? counter++ : 0;
    pending.push_back({question, step.op, value});
    std::cerr << "Holding question " << question << " for reverse delivery\n";
  }
  reply();
}

// A successful first read establishes the connection. Close it only once
// every read in the second batch has reached us and is still unanswered.
void runDisconnect(const Scenario& scenario) {
  std::optional<uint32_t> bootstrap;
  std::vector<uint32_t> held;
  unsigned batch = 0;
  unsigned successfulReads = 0;
  unsigned probes = 0;
  for (auto step: scenario.steps) {
    if (step.op == Operation::SYNC) {
      ++batch;
      continue;
    }
    KJ_REQUIRE(step.source == 0 && batch <= 2);
    if (batch == 2) {
      KJ_REQUIRE(step.op == Operation::REJECT, "expected a read on the disconnected import");
      ++probes;
      continue;
    }
    auto incoming = receiveCall(bootstrap);
    auto call = incoming->getRoot<Message>().getCall();
    checkTarget(call.getTarget(), *bootstrap, true);
    KJ_REQUIRE(call.getMethodId() == 1, "expected a read");
    if (batch == 0) {
      KJ_REQUIRE(step.op == Operation::READ && step.arg == 0);
      ++successfulReads;
      sendResults(call.getQuestionId(), [](Payload::Builder payload) {
        payload.getContent().initAs<Node::ReadResults>().setValue(0);
      });
    } else {
      KJ_REQUIRE(step.op == Operation::REJECT);
      auto id = call.getQuestionId();
      KJ_REQUIRE(std::find(held.begin(), held.end(), id) == held.end(), "duplicate question", id);
      held.push_back(id);
      std::cerr << "Holding read question " << id << " until disconnect\n";
    }
  }
  KJ_REQUIRE(successfulReads == 1 && held.size() >= 2 && probes > 0,
             "expected a successful read, outstanding reads, and a post-disconnect read");
  // Returning from main closes the socket without sending any Return for held reads.
}

// begin returns a promise and a separate reference to its eventual destination.
// Resolve messages precede the corresponding advance acknowledgements on the wire.
void runResolve(const Scenario& scenario) {
  std::optional<uint32_t> bootstrap;
  uint32_t beginId;
  {
    auto first = receiveCall(bootstrap);
    auto begin = first->getRoot<Message>().getCall();
    checkTarget(begin.getTarget(), *bootstrap, true);
    KJ_REQUIRE(begin.getMethodId() == 5, "expected begin");
    beginId = begin.getQuestionId();
  }
  sendResults(beginId, [](Payload::Builder payload) {
    capnp::BuilderCapabilityTable caps;
    auto result = caps.imbue(payload.getContent()).initAs<Node::BeginResults>();
    result.setPending(makeNode(0));
    result.setDestination(makeNode(40));
    auto table = payload.initCapTable(2);
    table[0].setSenderPromise(1);
    table[1].setSenderHosted(3);
  });

  std::vector<Node::Stage> stages;
  size_t expectedNext = 0;
  for (auto step: scenario.steps) {
    if (step.op == Operation::ADVANCE) stages.push_back(static_cast<Node::Stage>(step.arg));
    if (step.op == Operation::NEXT) ++expectedNext;
  }
  KJ_REQUIRE(stages.size() == 2 && stages[0] == Node::Stage::CHAIN &&
             stages[1] != Node::Stage::CHAIN, "expected two resolution stages");
  struct PendingCall { uint32_t question; uint16_t method; };
  std::vector<PendingCall> held;
  uint32_t counter = 40;
  bool chained = false;
  std::optional<Node::Stage> terminal;
  auto answer = [&](uint32_t question, uint16_t method, bool broken) {
    if (broken) {
      sendMessage([question](Message::Builder msg) {
        auto ret = msg.initReturn();
        ret.setAnswerId(question);
        ret.initException().setReason("fixture rejection");
      });
    } else if (method == 2) {
      sendResults(question, [&](Payload::Builder p) {
        p.getContent().initAs<Node::NextResults>().setValue(counter++);
      });
    } else {
      sendResults(question, [](Payload::Builder p) {
        p.getContent().initAs<Node::ReadResults>().setValue(40);
      });
    }
  };

  for (;;) {
    auto incoming = receiveCall(bootstrap);
    auto call = incoming->getRoot<Message>().getCall();
    auto method = call.getMethodId();
    auto question = call.getQuestionId();
    if (method == 6) {
      checkTarget(call.getTarget(), *bootstrap, true);
      auto stage = call.getParams().getContent().getAs<Node::AdvanceParams>().getStage();
      KJ_REQUIRE(!terminal && stage == stages[chained ? 1 : 0], "wrong resolution order");
      sendMessage([stage](Message::Builder msg) {
        auto resolve = msg.initResolve();
        resolve.setPromiseId(stage == Node::Stage::CHAIN ? 1 : 2);
        switch (stage) {
          case Node::Stage::CHAIN: resolve.initCap().setSenderPromise(2); break;
          case Node::Stage::FULFILL: resolve.initCap().setSenderHosted(3); break;
          case Node::Stage::REJECT: resolve.initException().setReason("fixture rejection"); break;
        }
      });
      if (stage == Node::Stage::CHAIN) {
        chained = true;
      } else {
        terminal = stage;
        for (auto item: held) answer(item.question, item.method, stage == Node::Stage::REJECT);
        held.clear();
      }
      sendResults(question, [](Payload::Builder p) { p.getContent().initAs<Node::AdvanceResults>(); });
      continue;
    }
    auto target = call.getTarget();
    uint32_t id;
    if (target.isImportedCap()) {
      id = target.getImportedCap();
    } else {
      auto promise = target.getPromisedAnswer();
      // A runtime can retain the promised-answer route after begin returns.
      std::optional<uint16_t> field;
      for (auto op: promise.getTransform()) {
        if (op.isNoop()) continue;
        KJ_REQUIRE(!field && op.isGetPointerField(), "unexpected transform");
        field = op.getGetPointerField();
      }
      if (!field && promise.getQuestionId() == *bootstrap) id = 0;
      else {
        KJ_REQUIRE(promise.getQuestionId() == beginId && field && *field < 2, "wrong target");
        id = *field == 0 ? 1 : 3;
      }
    }
    if (id == 0 && method == 1) {
      KJ_REQUIRE(terminal.has_value() && counter == 40 + expectedNext, "early root marker", counter);
      sendResults(question, [](Payload::Builder p) { p.getContent().initAs<Node::ReadResults>(); });
      return;
    }
    KJ_REQUIRE(method == 1 || method == 2, "expected read or next");
    KJ_REQUIRE(id == 1 || (chained && id == 2) || id == 3, "unknown export", id);
    if (id != 3 && !terminal) held.push_back({question, method});
    else answer(question, method, id != 3 && terminal == Node::Stage::REJECT);
  }
}

template <typename Check>
void receiveReturn(Check check) {
  for (;;) {
    capnp::StreamFdMessageReader incoming(STDIN_FILENO);
    auto message = incoming.getRoot<Message>();
    // The peer can export a promise for a Node. We only call promised answers
    // and hold any references introduced by Resolve until the connection closes.
    if (message.isResolve()) continue;
    KJ_REQUIRE(message.isReturn(), "expected Return", static_cast<unsigned>(message.which()));
    check(message.getReturn());
    return;
  }
}

void finish(uint32_t id, bool releaseResultCaps = true) {
  sendMessage([=](Message::Builder message) {
    auto fin = message.initFinish();
    fin.setQuestionId(id);
    fin.setReleaseResultCaps(releaseResultCaps);
  });
}

void runQuestionReuse(const Scenario& scenario) {
  // Keep bootstrap question 0 alive. Every round assigns question 1 to a
  // different branch and pipelines question 2 onto the new branch's child.
  sendMessage([](Message::Builder msg) { msg.initBootstrap().setQuestionId(0); });
  receiveReturn([](capnp::rpc::Return::Reader ret) {
    KJ_REQUIRE(ret.getAnswerId() == 0 && ret.isResults(), "bootstrap failed");
  });
  size_t index = 0;
  uint32_t slot = 0;
  while (index < scenario.steps.size()) {
    auto branch = scenario.steps.at(index++);
    auto read = scenario.steps.at(index++);
    ++slot;
    KJ_REQUIRE(branch.op == Operation::BRANCH && branch.source == 0 && branch.arg != 255 &&
               read.op == Operation::READ && read.source == slot && read.arg == branch.arg,
               "expected root branch followed by read of its child");
    if (index < scenario.steps.size()) {
      KJ_REQUIRE(scenario.steps.at(index++).op == Operation::SYNC, "expected sync between rounds");
    }
    sendMessage([&](Message::Builder msg) {
      auto call = msg.initCall();
      call.setQuestionId(1);
      call.initTarget().initPromisedAnswer().setQuestionId(0);
      call.setInterfaceId(capnp::typeId<Node>());
      call.setMethodId(0);
      call.initParams().getContent().initAs<Node::BranchParams>().setDigit(branch.arg);
    });
    sendMessage([](Message::Builder msg) {
      auto call = msg.initCall();
      call.setQuestionId(2);
      auto target = call.initTarget().initPromisedAnswer();
      target.setQuestionId(1);
      target.initTransform(1)[0].setGetPointerField(0);
      call.setInterfaceId(capnp::typeId<Node>());
      call.setMethodId(1);
      call.initParams().getContent().initAs<Node::ReadParams>();
    });
    bool gotBranch = false;
    bool gotRead = false;
    while (!gotBranch || !gotRead) {
      receiveReturn([&](capnp::rpc::Return::Reader ret) {
        auto id = ret.getAnswerId();
        KJ_REQUIRE(ret.isResults(), "expected successful branch and read", id, slot);
        auto content = ret.getResults().getContent();
        if (id == 1 && !gotBranch) {
          KJ_REQUIRE(content.getAs<Node::BranchResults>().hasChild(), "missing child", slot);
          gotBranch = true;
        } else {
          KJ_REQUIRE(id == 2 && !gotRead, "unexpected answer ID", id, slot);
          auto value = content.getAs<Node::ReadResults>().getValue();
          KJ_REQUIRE(value == read.arg, "read reached the wrong child", slot, value, read.arg);
          gotRead = true;
        }
      });
    }
    finish(2);
    finish(1);
  }
  finish(0);
}

void release(uint32_t id, uint32_t count) {
  sendMessage([=](Message::Builder msg) {
    auto release = msg.initRelease();
    release.setId(id);
    release.setReferenceCount(count);
  });
}

void runReleaseAliases(const Scenario& scenario) {
  // Finish each question but retain its result. Even when the exporter
  // chooses the same ID for every bootstrap, each descriptor grants a ref.
  uint32_t exports[3];
  for (uint32_t q = 0; q < 3; ++q) {
    sendMessage([q](Message::Builder msg) { msg.initBootstrap().setQuestionId(q); });
    receiveReturn([&](capnp::rpc::Return::Reader ret) {
      KJ_REQUIRE(ret.getAnswerId() == q && ret.isResults(), "bootstrap failed", q);
      auto payload = ret.getResults();
      // Bootstrap content is a capability pointer to descriptor zero (rpc.capnp, Return).
      KJ_REQUIRE(payload.getContent().isCapability() && payload.getCapTable().size() > 0);
      auto cap = payload.getCapTable()[0];
      KJ_REQUIRE(cap.isSenderHosted() || cap.isSenderPromise(), "expected a bootstrap export");
      exports[q] = cap.isSenderHosted() ? cap.getSenderHosted() : cap.getSenderPromise();
    });
    finish(q, false);
  }

  KJ_REQUIRE(scenario.steps.size() == 2, "expected a counter call before and after Release");
  for (size_t i = 0; i < 2; ++i) {
    auto step = scenario.steps[i];
    KJ_REQUIRE(step.op == Operation::NEXT && step.source == 0);
    if (i == 1) {
      if (exports[0] == exports[1]) {
        release(exports[0], 2);
      } else {
        release(exports[0], 1);
        release(exports[1], 1);
      }
    }
    sendMessage([&](Message::Builder msg) {
      auto call = msg.initCall();
      call.setQuestionId(3);
      call.initTarget().setImportedCap(exports[i == 0 ? 0 : 2]);
      call.setInterfaceId(capnp::typeId<Node>());
      call.setMethodId(2);
      call.initParams().getContent().initAs<Node::NextParams>();
    });
    receiveReturn([&](capnp::rpc::Return::Reader ret) {
      KJ_REQUIRE(ret.getAnswerId() == 3 && ret.isResults(), "counter call failed", i);
      auto value = ret.getResults().getContent().getAs<Node::NextResults>().getValue();
      KJ_REQUIRE(value == step.arg, "wrong counter through bootstrap alias", value, step.arg);
    });
    finish(3);
  }
  release(exports[2], 1);
}

void shutdownWrites() {
  if (shutdown(STDOUT_FILENO, SHUT_WR) < 0) {
    throw std::system_error(errno, std::generic_category(), "shutdown");
  }
}

void waitForDisconnect() {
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
    switch (scenario.peer) {
      case PeerMode::LOOPBACK: {
        auto stream = io.lowLevelProvider->wrapSocketFd(STDIN_FILENO);
        runLoopbackServer(*stream, io.waitScope);
        break;
      }
      case PeerMode::CLIENT: {
        auto stream = io.lowLevelProvider->wrapSocketFd(STDIN_FILENO);
        runClient(scenario, *stream, io.waitScope);
        break;
      }
      case PeerMode::RESOLVE:
        runResolve(scenario);
        waitForDisconnect();
        break;
      case PeerMode::GATED_CHAIN:
        runGatedChain(scenario);
        waitForDisconnect();
        break;
      case PeerMode::REVERSE_RETURNS:
        runReverseReturns(scenario);
        waitForDisconnect();
        break;
      case PeerMode::DISCONNECT:
        runDisconnect(scenario);
        break;
      case PeerMode::RELEASE_ALIASES:
        runReleaseAliases(scenario);
        shutdownWrites();
        waitForDisconnect();
        break;
      case PeerMode::REUSE_QUESTIONS:
        runQuestionReuse(scenario);
        shutdownWrites();
        waitForDisconnect();
        break;
    }
    return 0;
  } catch (const std::exception& e) {
    std::cerr << e.what() << '\n';
    return 1;
  }
}
