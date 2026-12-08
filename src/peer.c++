#include "fixture.h"
#include "wire.h"
#include <kj/debug.h>
#include <algorithm>
#include <cerrno>
#include <iostream>
#include <optional>
#include <system_error>
#include <sys/socket.h>
#include <unistd.h>

namespace wire {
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

uint32_t receiveBegin(std::optional<uint32_t>& bootstrap) {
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
  return beginId;
}

kj::Maybe<capnp::rpc::CapDescriptor::Reader> capField(Payload::Reader payload, unsigned field) {
  // Read the pointer through a table that records the index it selects.
  class IndexTable final: public capnp::_::CapTableReader {
  public:
    std::optional<uint> index;
    kj::Maybe<kj::Own<capnp::ClientHook>> extractCap(uint i) override {
      index = i;
      return capnp::ClientHook::from(makeNode(0));
    }
  } table;
  capnp::BuilderCapabilityTable registersBrokenCapFactory;
  auto pointer = capnp::_::PointerHelpers<capnp::AnyPointer>::getInternalReader(payload.getContent());
  auto pointers = capnp::AnyPointer::Reader(pointer.imbue(&table)).getAs<capnp::AnyStruct>()
      .getPointerSection();
  if (field >= pointers.size()) return nullptr;
  pointers[field].getAs<capnp::Capability>();
  if (!table.index) return nullptr;
  auto caps = payload.getCapTable();
  KJ_REQUIRE(*table.index < caps.size(), "capability index outside the cap table", *table.index);
  return caps[*table.index];
}

void finish(uint32_t id, bool releaseResultCaps) {
  sendMessage([=](Message::Builder message) {
    auto fin = message.initFinish();
    fin.setQuestionId(id);
    fin.setReleaseResultCaps(releaseResultCaps);
  });
}

void release(uint32_t id, uint32_t count) {
  sendMessage([=](Message::Builder msg) {
    auto release = msg.initRelease();
    release.setId(id);
    release.setReferenceCount(count);
  });
}

void shutdownWrites() {
  if (shutdown(STDOUT_FILENO, SHUT_WR) < 0) {
    throw std::system_error(errno, std::generic_category(), "shutdown");
  }
}

}  // namespace wire

namespace {
using namespace wire;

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
  auto mode = scenario.peer;
  uint16_t failures = 0;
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
          if (mode == PeerMode::EXCEPTION_TYPES) {
            // Every defined type, then one from a future protocol revision.
            const uint16_t types[] = {0, 1, 2, 3, 77};
            auto type = types[failures++ % 5];
            capnp::AnyStruct::Builder(kj::mv(error)).getDataSection()[0] = type;
            std::cerr << "Exception type " << type << '\n';
          }
        });
      } else {
        sendMessage([&](Message::Builder message) {
          auto ret = message.initReturn();
          ret.setAnswerId(result.question);
          // The answer holds no capabilities, so the caller may skip Finish.
          ret.setNoFinishNeeded(mode == PeerMode::NO_FINISH);
          ret.initResults().getContent().initAs<Node::NextResults>().setValue(result.value);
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
void runDisconnect(const Scenario& scenario, bool abort) {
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
  if (abort) {
    std::cerr << "Sending Abort with " << held.size() << " reads outstanding\n";
    sendMessage([](Message::Builder message) {
      auto error = message.initAbort();
      error.setType(capnp::rpc::Exception::Type::FAILED);
      error.setReason("scripted abort");
    });
  }
  // Returning from main closes the socket without sending any Return for held reads.
}

// Two invoke calls carry the same caller-hosted Node. The first Return releases
// its parameter reference implicitly. The second reference must stay usable
// until its explicit Release.
void runCallbackAliases() {
  std::optional<uint32_t> bootstrap;
  struct Invoke { uint32_t question; uint32_t callback; };
  std::vector<Invoke> invokes;
  for (unsigned i = 0; i < 2; ++i) {
    auto incoming = receiveCall(bootstrap);
    auto call = incoming->getRoot<Message>().getCall();
    checkTarget(call.getTarget(), *bootstrap, true);
    KJ_REQUIRE(call.getMethodId() == 4, "expected invoke");
    auto cap = KJ_REQUIRE_NONNULL(capField(call.getParams(), 0), "missing callback");
    KJ_REQUIRE(cap.isSenderHosted() || cap.isSenderPromise(), "expected a caller-hosted callback");
    invokes.push_back({call.getQuestionId(),
                       cap.isSenderHosted() ? cap.getSenderHosted() : cap.getSenderPromise()});
  }
  std::cerr << "Callback exports " << invokes[0].callback << " and " << invokes[1].callback << '\n';
  auto callback = [](uint32_t exportId, uint32_t expected) {
    sendMessage([&](Message::Builder msg) {
      auto call = msg.initCall();
      call.setQuestionId(0);
      call.initTarget().setImportedCap(exportId);
      call.setInterfaceId(capnp::typeId<Node>());
      call.setMethodId(2);
      call.initParams().getContent().initAs<Node::NextParams>();
    });
    for (;;) {
      capnp::StreamFdMessageReader incoming(STDIN_FILENO);
      auto message = incoming.getRoot<Message>();
      if (message.isFinish() || message.isRelease() || message.isResolve()) continue;
      KJ_REQUIRE(message.isReturn(), "expected Return", static_cast<unsigned>(message.which()));
      auto ret = message.getReturn();
      KJ_REQUIRE(ret.getAnswerId() == 0 && ret.isResults(), "callback failed", exportId, expected);
      auto value = ret.getResults().getContent().getAs<Node::NextResults>().getValue();
      KJ_REQUIRE(value == expected, "wrong callback counter", value, expected);
      break;
    }
    finish(0);
  };
  callback(invokes[0].callback, 40);
  callback(invokes[1].callback, 41);
  for (unsigned i = 0; i < 2; ++i) {
    sendMessage([&](Message::Builder message) {
      auto ret = message.initReturn();
      ret.setAnswerId(invokes[i].question);
      ret.setReleaseParamCaps(i == 0);
      ret.initResults().getContent().initAs<Node::InvokeResults>().setValue(40 + i);
    });
  }
  for (unsigned round = 0; round < 2; ++round) {
    auto incoming = receiveCall(bootstrap);
    auto call = incoming->getRoot<Message>().getCall();
    checkTarget(call.getTarget(), *bootstrap, true);
    KJ_REQUIRE(call.getMethodId() == 1, "expected a root read");
    if (round == 0) callback(invokes[1].callback, 42);
    else release(invokes[1].callback, 1);
    sendResults(call.getQuestionId(), [](Payload::Builder p) {
      p.getContent().initAs<Node::ReadResults>();
    });
  }
}

// begin returns a promise and a separate reference to its eventual destination.
// Resolve messages precede the corresponding advance acknowledgements on the wire.
void runResolve(const Scenario& scenario) {
  std::optional<uint32_t> bootstrap;
  auto beginId = receiveBegin(bootstrap);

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

// Keep the begin answer alive so its pending field can be addressed regardless
// of whether the implementation exported it as a promise or a forwarding proxy.
void runFinishParent(const Scenario& scenario) {
  const auto& steps = scenario.steps;
  KJ_REQUIRE(steps.size() == 4 && steps[0].op == Operation::BEGIN && steps[0].source == 0 &&
             steps[1].op == Operation::BRANCH && steps[1].source == 1 &&
             steps[2].op == Operation::READ && steps[2].source == 3 &&
             steps[3].op == Operation::ADVANCE && steps[3].source == 0 &&
             steps[3].arg == static_cast<uint32_t>(Node::Stage::FULFILL));
  sendMessage([](Message::Builder m) { m.initBootstrap().setQuestionId(0); });
  auto waitResults = [](uint32_t id) {
    receiveReturn([id](capnp::rpc::Return::Reader ret) {
      KJ_REQUIRE(ret.getAnswerId() == id && ret.isResults(), "failed setup", id);
    });
  };
  waitResults(0);
  auto callOnAnswer = [](Message::Builder m, uint32_t id, uint16_t method,
                         uint32_t parent, bool child) {
    auto call = m.initCall();
    call.setQuestionId(id);
    call.setInterfaceId(capnp::typeId<Node>());
    call.setMethodId(method);
    auto target = call.initTarget().initPromisedAnswer();
    target.setQuestionId(parent);
    if (child) target.initTransform(1)[0].setGetPointerField(0);
    return call.initParams().getContent();
  };
  sendMessage([&](Message::Builder m) {
    callOnAnswer(m, 1, 5, 0, false).initAs<Node::BeginParams>();
  });
  waitResults(1);
  sendMessage([&](Message::Builder m) {
    callOnAnswer(m, 2, 0, 1, true).initAs<Node::BranchParams>().setDigit(steps[1].arg);
  });
  sendMessage([&](Message::Builder m) {
    callOnAnswer(m, 3, 1, 2, true).initAs<Node::ReadParams>();
  });
  finish(2);
  sendMessage([&](Message::Builder m) {
    callOnAnswer(m, 4, 6, 0, false).initAs<Node::AdvanceParams>().setStage(Node::Stage::FULFILL);
  });
  bool seen[5] = {};
  while (!seen[2] || !seen[3] || !seen[4]) {
    receiveReturn([&](capnp::rpc::Return::Reader ret) {
      auto id = ret.getAnswerId();
      KJ_REQUIRE(id >= 2 && id <= 4 && !seen[id], "unexpected Return", id);
      seen[id] = true;
      if (id == 2) {
        KJ_REQUIRE(ret.isResults() || ret.isCanceled(), "unexpected discarded branch outcome");
      } else {
        KJ_REQUIRE(ret.isResults(), "live question failed after parent Finish", id);
        if (id == 3) {
          auto value = ret.getResults().getContent().getAs<Node::ReadResults>().getValue();
          KJ_REQUIRE(value == steps[2].arg, "wrong pipelined child after Finish", value);
        }
        finish(id);
      }
    });
  }
  finish(1);
  finish(0);
}

// Export ID 0 is the retained root. ID 1 independently designates the same
// object and appears exactly once, in the discarded echo result.
void runFinishCrossing() {
  enum class Phase { FIRST_NEXT, ECHO, BEFORE_DISCARD, AFTER_DISCARD, SECOND_NEXT, FINAL_READ, DONE };
  Phase phase = Phase::FIRST_NEXT;
  std::optional<uint32_t> bootstrap, echo, finalRead;
  bool bootstrapFinished = false;
  bool rootReleased = false;
  bool echoFinished = false;
  bool aliasReleased = false;
  bool delivered = false;
  bool completed = false;
  uint32_t counter = 0;
  capnp::MallocMessageBuilder held;
  auto deliver = [&]() {
    if (!delivered) {
      capnp::writeMessageToFd(STDOUT_FILENO, held);
      delivered = true;
    }
  };
  auto readResult = [](uint32_t question) {
    sendResults(question, [](Payload::Builder p) { p.getContent().initAs<Node::ReadResults>(); });
  };

  kj::FdInputStream fd(STDIN_FILENO);
  kj::BufferedInputStreamWrapper input(fd);
  while (input.tryGetReadBuffer().size() > 0) {
    capnp::InputStreamMessageReader incoming(input);
    auto m = incoming.getRoot<Message>();
    if (m.isBootstrap()) {
      KJ_REQUIRE(!bootstrap, "duplicate bootstrap");
      bootstrap = m.getBootstrap().getQuestionId();
      returnNode(*bootstrap, 0, true);
    } else if (m.isFinish()) {
      auto f = m.getFinish();
      if (!bootstrapFinished && bootstrap == f.getQuestionId()) {
        bootstrapFinished = true;
        if (f.getReleaseResultCaps()) {
          KJ_REQUIRE(!rootReleased, "root released twice");
          rootReleased = true;
        }
      } else if (!echoFinished && echo == f.getQuestionId()) {
        KJ_REQUIRE(phase != Phase::BEFORE_DISCARD, "echo finished before discard barrier");
        echoFinished = true;
        if (f.getReleaseResultCaps()) {
          KJ_REQUIRE(!aliasReleased, "discarded echo released twice");
          aliasReleased = true;
        }
        std::cerr << "Echo Finish " << (delivered ? "after" : "before") << " Return delivery\n";
        deliver();
      }
    } else if (m.isRelease()) {
      auto r = m.getRelease();
      KJ_REQUIRE(r.getReferenceCount() == 1, "wrong release count", r.getId());
      if (r.getId() == 0) {
        KJ_REQUIRE(!rootReleased, "root released twice");
        rootReleased = true;
      } else {
        KJ_REQUIRE(r.getId() == 1 && delivered && !aliasReleased, "unexpected Release", r.getId());
        aliasReleased = true;
      }
    } else if (m.isAbort() && completed) {
      break;  // Some runtimes send Abort during connection teardown.
    } else {
      KJ_REQUIRE(m.isCall() && bootstrap.has_value(), "expected a root call",
                 static_cast<unsigned>(m.which()));
      auto call = m.getCall();
      auto target = call.getTarget();
      checkTarget(target, *bootstrap, true);
      KJ_REQUIRE(target.isImportedCap() ? !rootReleased : !bootstrapFinished, "root reference expired");
      KJ_REQUIRE(call.getInterfaceId() == capnp::typeId<Node>() && call.getSendResultsTo().isCaller());
      auto id = call.getQuestionId();
      switch (phase) {
        case Phase::FIRST_NEXT:
        case Phase::SECOND_NEXT:
          KJ_REQUIRE(call.getMethodId() == 2, "expected next on the retained root");
          if (phase == Phase::SECOND_NEXT) deliver();  // Allow deferred Finish.
          sendResults(id, [&](Payload::Builder p) {
            p.getContent().initAs<Node::NextResults>().setValue(counter++);
          });
          phase = counter == 1 ? Phase::ECHO : Phase::FINAL_READ;
          break;
        case Phase::ECHO: {
          KJ_REQUIRE(call.getMethodId() == 3 && call.getParams().getContent()
                     .getAs<Node::EchoParams>().hasNode(), "expected echo(root)");
          echo = id;
          auto ret = held.initRoot<Message>().initReturn();
          ret.setAnswerId(id);
          auto p = ret.initResults();
          capnp::BuilderCapabilityTable caps;
          caps.imbue(p.getContent()).initAs<Node::EchoResults>().setNode(makeNode(0));
          p.initCapTable(1)[0].setSenderHosted(1);
          phase = Phase::BEFORE_DISCARD;
          break;
        }
        case Phase::BEFORE_DISCARD:
        case Phase::AFTER_DISCARD:
          KJ_REQUIRE(call.getMethodId() == 1, "expected a discard barrier");
          // The second round trip lets the runtime flush asynchronous cancellation.
          readResult(id);
          phase = phase == Phase::BEFORE_DISCARD ? Phase::AFTER_DISCARD : Phase::SECOND_NEXT;
          break;
        case Phase::FINAL_READ:
          KJ_REQUIRE(call.getMethodId() == 1, "expected final root read");
          if (!echoFinished || !aliasReleased) {
            std::cerr << "Final read waiting for discarded echo reference\n";
          }
          finalRead = id;
          phase = Phase::DONE;
          break;
        case Phase::DONE: KJ_FAIL_REQUIRE("unexpected call after final root read");
      }
    }
    if (finalRead && echoFinished && aliasReleased && !completed) {
      readResult(*finalRead);
      completed = true;
    }
  }
  KJ_REQUIRE(completed, "disconnected before accounting for discarded result");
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
      case PeerMode::FINISH_PARENT:
        runFinishParent(scenario);
        shutdownWrites();
        waitForDisconnect();
        break;
      case PeerMode::FINISH_CROSSING:
        runFinishCrossing();
        break;
      case PeerMode::TRIBBLE:
      case PeerMode::TRIBBLE_RESOLVE:
        runTribbleServer(scenario.peer);
        break;
      case PeerMode::REDIRECT: {
        auto stream = io.lowLevelProvider->wrapSocketFd(STDIN_FILENO);
        runRedirectServer(*stream, io.waitScope);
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
      case PeerMode::NO_FINISH:
      case PeerMode::EXCEPTION_TYPES:
        runReverseReturns(scenario);
        waitForDisconnect();
        break;
      case PeerMode::DISCONNECT:
      case PeerMode::ABORT:
        runDisconnect(scenario, scenario.peer == PeerMode::ABORT);
        break;
      case PeerMode::PROXY_DISEMBARGO:
      case PeerMode::PROXY_DISEMBARGO_PROMISE:
      case PeerMode::PROXY_DISEMBARGO_FINISH:
        runWireProxy(scenario.peer);
        break;
      case PeerMode::CALLBACK_ALIASES:
        runCallbackAliases();
        waitForDisconnect();
        break;
      default:
        runWireCallee(scenario.peer);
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
