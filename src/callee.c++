#include "fixture.h"
#include "wire.h"
#include <capnp/any.h>
#include <kj/debug.h>
#include <kj/io.h>
#include <iostream>
#include <map>
#include <set>
#include <vector>

// Wire-level client schedules. The adapter serves its ordinary root Node and
// needs no case-specific support.
namespace {
using namespace wire;
using capnp::rpc::Call;
using capnp::rpc::CapDescriptor;
using capnp::rpc::Exception;
using capnp::rpc::Return;

constexpr uint16_t BRANCH = 0, READ = 1, NEXT = 2, ECHO = 3, INVOKE = 4, BEGIN = 5, ADVANCE = 6;
constexpr uint16_t UNKNOWN_METHOD = 0xffff;
constexpr uint32_t CALLBACK = 7;  // Export ID of the peer-hosted callback Node.

struct To {
  bool answer;
  uint32_t id;
  int field;
};
To cap(uint32_t id) { return {false, id, -1}; }
To answer(uint32_t question, int field = -1) { return {true, question, field}; }

struct Export {
  bool promise;
  uint32_t id;
};
Export exported(CapDescriptor::Reader descriptor) {
  KJ_REQUIRE(descriptor.isSenderHosted() || descriptor.isSenderPromise(),
             "expected an exported capability", static_cast<unsigned>(descriptor.which()));
  if (descriptor.isSenderPromise()) return {true, descriptor.getSenderPromise()};
  return {false, descriptor.getSenderHosted()};
}

// Put one capability pointer in the params and describe it in the cap table.
template <typename Describe>
void nodeParam(Call::Builder call, Describe describe) {
  auto payload = call.getParams();
  capnp::BuilderCapabilityTable caps;
  caps.imbue(payload.getContent()).initAs<Node::EchoParams>().setNode(makeNode(0));
  describe(payload.initCapTable(1)[0]);
}
void callbackParam(Call::Builder call) {
  nodeParam(call, [](CapDescriptor::Builder d) { d.setSenderHosted(CALLBACK); });
}
void noParams(Call::Builder) {}

void returnValue(uint32_t question, uint32_t value) {
  sendResults(question, [value](Payload::Builder p) {
    p.getContent().initAs<Node::NextResults>().setValue(value);
  });
}

uint32_t valueOf(Return::Reader ret) {
  if (ret.isException()) {
    KJ_FAIL_REQUIRE("expected results", ret.getAnswerId(), ret.getException().getReason());
  }
  KJ_REQUIRE(ret.isResults(), "expected results", ret.getAnswerId(),
             static_cast<unsigned>(ret.which()));
  return ret.getResults().getContent().getAs<Node::NextResults>().getValue();
}

class Driver {
public:
  explicit Driver(bool bootstrap = true): input(fd) {
    if (bootstrap) {
      sendBootstrap();
      root = awaitBootstrap();
      finish(0, false);
    }
  }

  uint32_t root = 0;

  void sendBootstrap() {
    sendMessage([](Message::Builder m) { m.initBootstrap().setQuestionId(0); });
    open.insert(0);
  }

  uint32_t awaitBootstrap() {
    auto ret = await(0);
    KJ_REQUIRE(ret.isResults(), "bootstrap failed");
    auto payload = ret.getResults();
    KJ_REQUIRE(payload.getContent().isCapability() && payload.getCapTable().size() > 0);
    return exported(payload.getCapTable()[0]).id;
  }

  template <typename Fill>
  void call(uint32_t question, To to, uint16_t method, Fill fill, bool fragmented = false) {
    KJ_REQUIRE(open.insert(question).second, "question ID in use", question);
    // One-word segments force far pointers between every object of the message.
    capnp::MallocMessageBuilder message(fragmented ? 1 : capnp::SUGGESTED_FIRST_SEGMENT_WORDS,
        fragmented ? capnp::AllocationStrategy::FIXED_SIZE : capnp::SUGGESTED_ALLOCATION_STRATEGY);
    auto call = message.initRoot<Message>().initCall();
    call.setQuestionId(question);
    call.setInterfaceId(capnp::typeId<Node>());
    call.setMethodId(method);
    auto target = call.initTarget();
    if (to.answer) {
      auto promised = target.initPromisedAnswer();
      promised.setQuestionId(to.id);
      if (to.field >= 0) promised.initTransform(1)[0].setGetPointerField(to.field);
    } else {
      target.setImportedCap(to.id);
    }
    call.initParams().getContent().initAs<Node::ReadParams>();
    fill(call);
    if (fragmented) KJ_REQUIRE(message.getSegmentsForOutput().size() > 2, "message not fragmented");
    capnp::writeMessageToFd(STDOUT_FILENO, message);
  }

  void finish(uint32_t question, bool releaseResultCaps = true) {
    KJ_REQUIRE(open.erase(question) == 1, "question not open", question);
    wire::finish(question, releaseResultCaps);
  }

  // The reader stays valid until the next message is read.
  Message::Reader read() {
    KJ_REQUIRE(input.tryGetReadBuffer().size() > 0, "adapter disconnected");
    current = kj::heap<capnp::InputStreamMessageReader>(input);
    auto message = current->getRoot<Message>();
    trace(message);
    return message;
  }

  // Set aside messages that a sequential schedule consumes later.
  bool stash(Message::Reader m) {
    if (m.isReturn()) {
      auto id = m.getReturn().getAnswerId();
      KJ_REQUIRE(open.count(id) && !returns.count(id), "unexpected Return", id);
      returns[id] = kj::mv(current);
    } else if (m.isResolve()) {
      resolves.push_back(kj::mv(current));
    } else {
      return m.isFinish() || m.isRelease();
    }
    return true;
  }

  Return::Reader await(uint32_t question) {
    for (;;) {
      auto found = returns.find(question);
      if (found != returns.end()) {
        held = kj::mv(found->second);
        returns.erase(found);
        return held->getRoot<Message>().getReturn();
      }
      auto m = read();
      KJ_REQUIRE(stash(m), "unexpected message", static_cast<unsigned>(m.which()));
    }
  }

  uint32_t value(uint32_t question) { return valueOf(await(question)); }

  void expectValue(uint32_t question, uint32_t expected) {
    auto actual = value(question);
    KJ_REQUIRE(actual == expected, "unexpected result", question, actual, expected);
  }

  void expectException(uint32_t question, kj::Maybe<Exception::Type> type = nullptr) {
    auto ret = await(question);
    KJ_REQUIRE(ret.isException(), "expected an exception", question,
               static_cast<unsigned>(ret.which()));
    KJ_IF_MAYBE(t, type) {
      KJ_REQUIRE(ret.getException().getType() == *t, "wrong exception type", question,
                 static_cast<unsigned>(ret.getException().getType()));
    }
  }

  // Wait for the adapter to call next() on the callback export.
  Call::Reader awaitCallback() {
    for (;;) {
      auto m = read();
      if (m.isCall()) return checkCallback(m.getCall());
      KJ_REQUIRE(stash(m), "unexpected message", static_cast<unsigned>(m.which()));
    }
  }

  static Call::Reader checkCallback(Call::Reader call) {
    auto target = call.getTarget();
    KJ_REQUIRE(target.isImportedCap() && target.getImportedCap() == CALLBACK,
               "expected a call on the callback export");
    KJ_REQUIRE(call.getInterfaceId() == capnp::typeId<Node>() && call.getMethodId() == NEXT,
               "expected next on the callback");
    return call;
  }

  kj::Maybe<capnp::rpc::Resolve::Reader> resolution(uint32_t promise) {
    for (auto& message: resolves) {
      auto resolve = message->getRoot<Message>().getResolve();
      if (resolve.getPromiseId() == promise) return resolve;
    }
    return nullptr;
  }

  capnp::rpc::Resolve::Reader awaitResolve(uint32_t promise) {
    for (;;) {
      KJ_IF_MAYBE(resolve, resolution(promise)) return *resolve;
      auto m = read();
      KJ_REQUIRE(stash(m), "unexpected message", static_cast<unsigned>(m.which()));
    }
  }

  // Finish what is still open, half-close, and inspect what the adapter sends
  // before it disconnects.
  template <typename Handle>
  void drain(Handle handle) {
    while (!open.empty()) finish(*open.begin());
    shutdownWrites();
    while (input.tryGetReadBuffer().size() > 0) {
      capnp::InputStreamMessageReader incoming(input);
      trace(incoming.getRoot<Message>());
      handle(incoming.getRoot<Message>());
    }
  }

  void close() {
    drain([](Message::Reader m) {
      KJ_REQUIRE(m.isFinish() || m.isRelease() || m.isResolve() || m.isAbort() || m.isReturn(),
                 "unexpected message during shutdown", static_cast<unsigned>(m.which()));
    });
  }

private:
  // Record what the adapter sent. The runner shows this log when a case fails.
  static void trace(Message::Reader m) {
    std::cerr << "Received ";
    switch (m.which()) {
      case Message::CALL: {
        auto call = m.getCall();
        std::cerr << "Call " << call.getQuestionId() << " method " << call.getMethodId();
        break;
      }
      case Message::RETURN: {
        auto ret = m.getReturn();
        const char* kinds[] = {"results", "exception", "canceled", "resultsSentElsewhere",
                               "takeFromOtherQuestion", "acceptFromThirdParty"};
        auto kind = static_cast<unsigned>(ret.which());
        std::cerr << "Return " << ret.getAnswerId() << ' ' << (kind < 6 ? kinds[kind] : "unknown");
        break;
      }
      case Message::FINISH: std::cerr << "Finish " << m.getFinish().getQuestionId(); break;
      case Message::RELEASE:
        std::cerr << "Release " << m.getRelease().getId() << " count "
                  << m.getRelease().getReferenceCount();
        break;
      case Message::RESOLVE: std::cerr << "Resolve " << m.getResolve().getPromiseId(); break;
      case Message::DISEMBARGO: std::cerr << "Disembargo"; break;
      case Message::UNIMPLEMENTED:
        std::cerr << "Unimplemented echoing message type "
                  << static_cast<unsigned>(m.getUnimplemented().which());
        break;
      case Message::ABORT: std::cerr << "Abort: " << m.getAbort().getReason().cStr(); break;
      default: std::cerr << "message type " << static_cast<unsigned>(m.which());
    }
    std::cerr << '\n';
  }

  kj::FdInputStream fd{STDIN_FILENO};
  kj::BufferedInputStreamWrapper input;
  kj::Own<capnp::MessageReader> current;
  kj::Own<capnp::MessageReader> held;
  std::map<uint32_t, kj::Own<capnp::MessageReader>> returns;
  std::vector<kj::Own<capnp::MessageReader>> resolves;
  std::set<uint32_t> open;
};

// Counts the references the adapter holds on the callback export.
struct CallbackRefs {
  int held;
  void released(uint32_t count) {
    KJ_REQUIRE(count <= static_cast<uint32_t>(held), "callback released too many times", count, held);
    held -= count;
  }
  bool observe(Message::Reader m) {
    if (!m.isRelease()) return false;
    auto release = m.getRelease();
    KJ_REQUIRE(release.getId() == CALLBACK, "Release of unknown export", release.getId());
    released(release.getReferenceCount());
    return true;
  }
};

void unknownInterface() {
  Driver d;
  d.call(1, cap(d.root), 0, [](Call::Builder c) { c.setInterfaceId(0xf00dfacec0ffee01ull); });
  d.call(2, cap(d.root), NEXT, noParams);
  d.expectException(1, Exception::Type::UNIMPLEMENTED);
  d.expectValue(2, 0);
  d.call(3, cap(d.root), NEXT, noParams);
  d.expectValue(3, 1);
  d.close();
}

void unimplementedMessage() {
  Driver d;
  auto echoed = [&]() {
    for (;;) {
      auto m = d.read();
      if (m.isUnimplemented()) return m.getUnimplemented();
      KJ_REQUIRE(d.stash(m), "expected unimplemented", static_cast<unsigned>(m.which()));
    }
  };
  // Level 4 message that no two-party implementation supports.
  sendMessage([&](Message::Builder m) {
    auto join = m.initJoin();
    join.setQuestionId(5);
    join.initTarget().setImportedCap(d.root);
  });
  auto join = echoed();
  KJ_REQUIRE(join.isJoin() && join.getJoin().getQuestionId() == 5, "Join not echoed",
             static_cast<unsigned>(join.which()));
  // A message type from a future protocol revision.
  sendMessage([](Message::Builder m) {
    auto data = capnp::AnyStruct::Builder(kj::mv(m)).getDataSection();
    data[0] = 200;
    data[1] = 0;
  });
  auto unknown = echoed();
  KJ_REQUIRE(static_cast<uint16_t>(unknown.which()) == 200, "unknown message not echoed",
             static_cast<unsigned>(unknown.which()));
  d.call(1, cap(d.root), NEXT, noParams);
  d.expectValue(1, 0);
  d.close();
}

void capDescriptors() {
  Driver d;
  auto digit = [](Call::Builder c) {
    c.getParams().getContent().initAs<Node::BranchParams>().setDigit(4);
  };
  d.call(1, cap(d.root), BRANCH, digit);
  KJ_REQUIRE(d.await(1).isResults(), "branch failed");
  // Name the adapter's own child by the answer that returned it.
  d.call(2, cap(d.root), ECHO, [](Call::Builder c) {
    nodeParam(c, [](CapDescriptor::Builder cap) {
      auto promised = cap.initReceiverAnswer();
      promised.setQuestionId(1);
      promised.initTransform(1)[0].setGetPointerField(0);
    });
  });
  d.call(3, answer(2, 0), READ, noParams);
  d.expectValue(3, 4);
  KJ_REQUIRE(d.await(2).isResults(), "echo of receiverAnswer failed");
  // Name the adapter's root by its export ID. invoke then calls the root itself.
  d.call(4, cap(d.root), INVOKE, [&](Call::Builder c) {
    nodeParam(c, [&](CapDescriptor::Builder cap) { cap.setReceiverHosted(d.root); });
  });
  d.expectValue(4, 0);
  d.call(5, cap(d.root), NEXT, noParams);
  d.expectValue(5, 1);
  // A descriptor of `none` is a null capability.
  d.call(6, cap(d.root), INVOKE, [](Call::Builder c) {
    nodeParam(c, [](CapDescriptor::Builder cap) { cap.setNone(); });
  });
  d.expectException(6);
  d.call(7, cap(d.root), NEXT, noParams);
  d.expectValue(7, 2);
  d.close();
}

void encoding() {
  Driver d(false);
  // Pipeline on the bootstrap answer before it returns. No-op transform steps
  // leave the path to the child field unchanged.
  d.sendBootstrap();
  d.call(1, answer(0), BRANCH, [](Call::Builder c) {
    c.getParams().getContent().initAs<Node::BranchParams>().setDigit(4);
  });
  d.call(2, answer(1), READ, [](Call::Builder c) {
    auto transform = c.getTarget().getPromisedAnswer().initTransform(3);
    transform[0].setNoop();
    transform[1].setGetPointerField(0);
    transform[2].setNoop();
  });
  d.root = d.awaitBootstrap();
  d.expectValue(2, 4);
  KJ_REQUIRE(d.await(1).isResults(), "branch failed");
  d.call(3, cap(d.root), BRANCH, [](Call::Builder c) {
    c.getParams().getContent().initAs<Node::BranchParams>().setDigit(7);
  }, true);
  d.call(4, answer(3, 0), READ, noParams, true);
  d.expectValue(4, 7);
  // A returned answer remains a valid target until its Finish.
  KJ_REQUIRE(d.await(3).isResults(), "branch failed");
  d.call(6, answer(3, 0), READ, noParams);
  d.expectValue(6, 7);
  // The hint permits the callee to skip pipelining support. The call still returns.
  d.call(5, cap(d.root), NEXT, [](Call::Builder c) { c.setNoPromisePipelining(true); });
  d.expectValue(5, 0);
  d.close();
}

// Many questions outstanding at once, with sparse IDs issued in descending order.
void concurrentCalls() {
  constexpr uint32_t COUNT = 256;
  Driver d;
  auto id = [](uint32_t i) { return 5000 - 3 * i; };
  for (uint32_t i = 0; i < COUNT; ++i) d.call(id(i), cap(d.root), NEXT, noParams);
  // Calls on one capability are delivered in the order sent.
  for (uint32_t i = COUNT; i-- > 0;) d.expectValue(id(i), i);
  for (uint32_t i = 0; i < COUNT; ++i) d.finish(id(i));
  d.call(1, cap(d.root), NEXT, noParams);
  d.expectValue(1, COUNT);
  d.close();
}

void releaseParams() {
  Driver d;
  CallbackRefs refs{2};
  uint32_t counter = 40;
  std::map<uint32_t, uint32_t> results;
  d.call(1, cap(d.root), INVOKE, callbackParam);
  d.call(2, cap(d.root), INVOKE, callbackParam);
  auto handle = [&](Message::Reader m) {
    if (m.isCall()) {
      KJ_REQUIRE(refs.held > 0, "callback used after release");
      returnValue(Driver::checkCallback(m.getCall()).getQuestionId(), counter++);
    } else if (m.isReturn()) {
      auto ret = m.getReturn();
      KJ_REQUIRE(results.emplace(ret.getAnswerId(), valueOf(ret)).second, "duplicate Return");
      if (ret.getReleaseParamCaps()) refs.released(1);
    } else if (!refs.observe(m)) {
      KJ_REQUIRE(m.isFinish() || m.isResolve(), "unexpected message",
                 static_cast<unsigned>(m.which()));
    }
  };
  while (results.size() < 2) handle(d.read());
  KJ_REQUIRE(results[1] == 40 && results[2] == 41, "wrong callback values", results[1], results[2]);
  d.finish(1);
  d.finish(2);
  if (refs.held > 0) std::cerr << "Waiting for " << refs.held << " callback references\n";
  while (refs.held > 0) handle(d.read());
  d.call(3, cap(d.root), READ, noParams);
  while (!results.count(3)) handle(d.read());
  KJ_REQUIRE(results[3] == 0);
  d.drain([&](Message::Reader m) { refs.observe(m); });
}

void cancelCallback() {
  Driver d;
  CallbackRefs refs{1};
  std::map<uint32_t, uint32_t> values;
  kj::Maybe<Return::Which> canceled;
  bool callbackFinished = false;
  d.call(1, cap(d.root), INVOKE, callbackParam);
  auto callback = d.awaitCallback().getQuestionId();
  auto handle = [&](Message::Reader m) {
    if (m.isReturn()) {
      auto ret = m.getReturn();
      if (ret.getAnswerId() == 1) {
        KJ_REQUIRE(canceled == nullptr, "duplicate Return for canceled call");
        KJ_REQUIRE(ret.isCanceled() || ret.isException() || ret.isResults(),
                   "unexpected outcome of canceled call", static_cast<unsigned>(ret.which()));
        if (ret.isResults()) KJ_REQUIRE(valueOf(ret) == 40, "wrong callback value");
        if (ret.getReleaseParamCaps()) refs.released(1);
        canceled = ret.which();
      } else {
        KJ_REQUIRE(values.emplace(ret.getAnswerId(), valueOf(ret)).second, "duplicate Return");
      }
    } else if (m.isFinish()) {
      KJ_REQUIRE(m.getFinish().getQuestionId() == callback && !callbackFinished,
                 "unexpected Finish", m.getFinish().getQuestionId());
      callbackFinished = true;
    } else if (!refs.observe(m)) {
      KJ_REQUIRE(m.isResolve(), "unexpected message", static_cast<unsigned>(m.which()));
    }
  };
  d.finish(1);
  // The connection keeps serving while the canceled call's callback is outstanding.
  d.call(2, cap(d.root), NEXT, noParams);
  while (!values.count(2)) handle(d.read());
  KJ_REQUIRE(values[2] == 0, "wrong root counter", values[2]);
  std::cerr << "Canceled call " << (canceled == nullptr ? "still pending" : "returned")
            << " before the callback completed\n";
  // A callee without early cancellation completes normally once the callback returns.
  returnValue(callback, 40);
  d.call(3, cap(d.root), NEXT, noParams);
  while (!values.count(3)) handle(d.read());
  KJ_REQUIRE(values[3] == 1, "wrong root counter", values[3]);
  if (canceled == nullptr || !callbackFinished || refs.held > 0) {
    std::cerr << "Waiting for Return of the canceled call, Finish of the callback, and its Release\n";
  }
  while (canceled == nullptr || !callbackFinished || refs.held > 0) handle(d.read());
  d.drain([&](Message::Reader m) {
    refs.observe(m);
    KJ_REQUIRE(!m.isReturn(), "unexpected Return during shutdown");
  });
}

void disconnectCallback() {
  Driver d;
  d.call(1, cap(d.root), INVOKE, callbackParam);
  d.awaitCallback();
  std::cerr << "Disconnecting with the callback outstanding\n";
  // Returning closes the socket. The server must still exit successfully.
}

void disembargo() {
  constexpr uint32_t EMBARGO = 99;
  Driver d;
  uint32_t counter = 40;
  std::map<uint32_t, uint32_t> redirected;  // Adapter question -> value sent elsewhere.
  std::map<uint32_t, uint32_t> values;
  bool echoReturned = false, embargoSent = false, embargoEchoed = false;
  unsigned callbacks = 0;
  d.call(1, cap(d.root), ECHO, callbackParam);
  d.call(2, answer(1, 0), NEXT, noParams);
  d.call(3, answer(1, 0), NEXT, noParams);
  while (!echoReturned || values.size() < 2 || (embargoSent && !embargoEchoed)) {
    auto m = d.read();
    if (m.isCall()) {
      auto call = Driver::checkCallback(m.getCall());
      KJ_REQUIRE(!embargoEchoed, "forwarded call arrived after its Disembargo");
      ++callbacks;
      if (call.getSendResultsTo().isYourself()) {
        redirected[call.getQuestionId()] = counter++;
        sendMessage([&](Message::Builder reply) {
          auto ret = reply.initReturn();
          ret.setAnswerId(call.getQuestionId());
          ret.setResultsSentElsewhere();
        });
      } else {
        returnValue(call.getQuestionId(), counter++);
      }
    } else if (m.isReturn()) {
      auto ret = m.getReturn();
      auto id = ret.getAnswerId();
      if (id == 1) {
        KJ_REQUIRE(ret.isResults() && !echoReturned, "echo failed");
        echoReturned = true;
        auto descriptor = KJ_REQUIRE_NONNULL(capField(ret.getResults(), 0), "echo returned null");
        if (descriptor.isReceiverHosted()) {
          KJ_REQUIRE(descriptor.getReceiverHosted() == CALLBACK, "wrong reflected export");
          // Earlier pipelined calls travel through the adapter. Ask it to
          // bounce a marker along the same route before using the direct path.
          sendMessage([&](Message::Builder out) {
            auto embargo = out.initDisembargo();
            auto target = embargo.initTarget().initPromisedAnswer();
            target.setQuestionId(1);
            target.initTransform(1)[0].setGetPointerField(0);
            embargo.getContext().setSenderLoopback(EMBARGO);
          });
          embargoSent = true;
        } else {
          exported(descriptor);  // A forwarding proxy needs no embargo.
          std::cerr << "Echo returned a proxy for the callback\n";
        }
      } else {
        KJ_REQUIRE((id == 2 || id == 3) && !values.count(id), "unexpected Return", id);
        if (ret.isTakeFromOtherQuestion()) {
          auto found = redirected.find(ret.getTakeFromOtherQuestion());
          KJ_REQUIRE(found != redirected.end(), "unknown redirected question");
          values[id] = found->second;
          redirected.erase(found);
        } else {
          values[id] = valueOf(ret);
        }
      }
    } else if (m.isDisembargo()) {
      auto embargo = m.getDisembargo();
      auto context = embargo.getContext();
      KJ_REQUIRE(embargoSent && !embargoEchoed && context.isReceiverLoopback() &&
                 context.getReceiverLoopback() == EMBARGO, "unexpected Disembargo");
      auto target = embargo.getTarget();
      KJ_REQUIRE(target.isImportedCap() && target.getImportedCap() == CALLBACK,
                 "Disembargo must target the reflected export");
      KJ_REQUIRE(callbacks == 2, "Disembargo overtook forwarded calls", callbacks);
      embargoEchoed = true;
    } else {
      KJ_REQUIRE(m.isFinish() || m.isRelease() || m.isResolve(), "unexpected message",
                 static_cast<unsigned>(m.which()));
    }
  }
  KJ_REQUIRE(callbacks == 2 && values[2] == 40 && values[3] == 41, "calls reordered",
             callbacks, values[2], values[3]);
  d.finish(3);
  d.finish(2);
  d.finish(1);
  d.call(4, cap(d.root), READ, noParams);
  for (;;) {
    auto m = d.read();
    if (m.isReturn()) {
      KJ_REQUIRE(m.getReturn().getAnswerId() == 4 && valueOf(m.getReturn()) == 0);
      break;
    }
    KJ_REQUIRE(m.isFinish() || m.isRelease() || m.isResolve(), "unexpected message",
               static_cast<unsigned>(m.which()));
  }
  d.close();
}

struct Begun {
  Export pending;
  Export destination;
};

Begun begin(Driver& d) {
  d.call(1, cap(d.root), BEGIN, noParams);
  auto ret = d.await(1);
  KJ_REQUIRE(ret.isResults(), "begin failed");
  auto payload = ret.getResults();
  Begun result{
      exported(KJ_REQUIRE_NONNULL(capField(payload, 0), "missing pending Node")),
      exported(KJ_REQUIRE_NONNULL(capField(payload, 1), "missing destination Node"))};
  d.finish(1, false);
  return result;
}

void advance(Call::Builder c) {
  c.getParams().getContent().initAs<Node::AdvanceParams>().setStage(Node::Stage::FULFILL);
}

// The reference carried by Resolve is independent of the promise and of the
// destination reference returned earlier.
void resolveExport() {
  Driver d;
  auto caps = begin(d);
  d.call(2, cap(caps.pending.id), NEXT, noParams);
  d.call(3, cap(d.root), ADVANCE, advance);
  uint32_t resolved = caps.pending.id;
  if (caps.pending.promise) {
    auto resolve = d.awaitResolve(caps.pending.id);
    KJ_REQUIRE(resolve.isCap(), "promise unexpectedly broken");
    resolved = exported(resolve.getCap()).id;
    std::cerr << "Promise export " << caps.pending.id << " resolved to export " << resolved << '\n';
    release(caps.pending.id, 1);
  } else {
    std::cerr << "Pending Node exported as a proxy\n";
  }
  KJ_REQUIRE(d.await(3).isResults(), "advance failed");
  d.expectValue(2, 40);
  release(caps.destination.id, 1);
  d.call(4, cap(resolved), NEXT, noParams);
  d.expectValue(4, 41);
  release(resolved, 1);
  d.call(5, cap(d.root), READ, noParams);
  d.expectValue(5, 0);
  d.close();
}

// Release crosses the Resolve that the advance triggers.
void releasePromise() {
  Driver d;
  auto caps = begin(d);
  d.call(2, cap(d.root), ADVANCE, advance);
  release(caps.pending.id, 1);
  KJ_REQUIRE(d.await(2).isResults(), "advance failed");
  d.call(3, cap(caps.destination.id), NEXT, noParams);
  d.expectValue(3, 40);
  if (caps.pending.promise) {
    KJ_IF_MAYBE(resolve, d.resolution(caps.pending.id)) {
      // The Resolve was in flight. Its capability carries a reference of its own.
      std::cerr << "Resolve arrived for the released promise\n";
      if (resolve->isCap()) release(exported(resolve->getCap()).id, 1);
    }
  }
  d.call(4, cap(caps.destination.id), NEXT, noParams);
  d.expectValue(4, 41);
  d.call(5, cap(d.root), READ, noParams);
  d.expectValue(5, 0);
  d.close();
}

// Answer the adapter's callback with the results of a call sent back to the adapter.
void redirect(bool fail) {
  Driver d;
  d.call(1, cap(d.root), INVOKE, callbackParam);
  auto callback = d.awaitCallback().getQuestionId();
  d.call(2, cap(d.root), fail ? UNKNOWN_METHOD : NEXT,
         [](Call::Builder c) { c.getSendResultsTo().setYourself(); });
  sendMessage([&](Message::Builder m) {
    auto ret = m.initReturn();
    ret.setAnswerId(callback);
    ret.setTakeFromOtherQuestion(2);
  });
  // The callback takes the outcome of the redirected call, whether a value or a failure.
  if (fail) d.expectException(1);
  else d.expectValue(1, 0);
  auto ret = d.await(2);
  KJ_REQUIRE(ret.isResultsSentElsewhere() || (fail && ret.isException()),
             "unexpected Return for the redirected call", static_cast<unsigned>(ret.which()));
  d.call(3, cap(d.root), NEXT, noParams);
  d.expectValue(3, fail ? 0 : 1);
  d.close();
}
}  // namespace

void runWireCallee(PeerMode mode) {
  switch (mode) {
    case PeerMode::UNKNOWN_INTERFACE: unknownInterface(); break;
    case PeerMode::UNIMPLEMENTED_MESSAGE: unimplementedMessage(); break;
    case PeerMode::CAP_DESCRIPTORS: capDescriptors(); break;
    case PeerMode::ENCODING: encoding(); break;
    case PeerMode::RELEASE_PARAMS: releaseParams(); break;
    case PeerMode::CANCEL_CALLBACK: cancelCallback(); break;
    case PeerMode::DISCONNECT_CALLBACK: disconnectCallback(); break;
    case PeerMode::DISEMBARGO: disembargo(); break;
    case PeerMode::RESOLVE_EXPORT: resolveExport(); break;
    case PeerMode::RELEASE_PROMISE: releasePromise(); break;
    case PeerMode::TAKE_FROM_OTHER: redirect(false); break;
    case PeerMode::REDIRECT_EXCEPTION: redirect(true); break;
    case PeerMode::CONCURRENT_CALLS: concurrentCalls(); break;
    default: KJ_FAIL_REQUIRE("not a wire-level callee schedule");
  }
}
