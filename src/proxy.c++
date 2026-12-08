#include "fixture.h"
#include "wire.h"
#include <kj/debug.h>
#include <deque>
#include <iostream>
#include <map>
#include <poll.h>
#include <set>
#include <sys/socket.h>

// Wire-level schedules for an adapter that proxies between two connections.
// The peer is the client on the front connection and the server on the back.
namespace {
using namespace wire;
using capnp::rpc::Call;
using capnp::rpc::CapDescriptor;
using capnp::rpc::Disembargo;
using capnp::rpc::Return;

constexpr int FRONT = STDIN_FILENO, BACK = 3;
constexpr uint16_t READ = 1, NEXT = 2, ECHO = 3;
constexpr uint32_t CALLBACK = 7;   // Front export: the client's own Node, counter 40.
constexpr uint32_t BACK_ROOT = 1;  // Back export: the server's bootstrap Node, value 0.

const char* name(int fd) { return fd == FRONT ? "front" : "back"; }

template <typename Fill>
void send(int fd, Fill fill) {
  capnp::MallocMessageBuilder message;
  fill(message.initRoot<Message>());
  capnp::writeMessageToFd(fd, message);
}

template <typename Fill>
void sendCall(int fd, uint32_t question, uint16_t method, Fill fill) {
  send(fd, [&](Message::Builder m) {
    auto call = m.initCall();
    call.setQuestionId(question);
    call.setInterfaceId(capnp::typeId<Node>());
    call.setMethodId(method);
    call.initParams().getContent().initAs<Node::ReadParams>();
    fill(call);
  });
}

void toCap(Call::Builder call, uint32_t id) { call.initTarget().setImportedCap(id); }
void toAnswerNode(MessageTarget::Builder target, uint32_t question) {
  auto promised = target.initPromisedAnswer();
  promised.setQuestionId(question);
  promised.initTransform(1)[0].setGetPointerField(0);
}

void sendValue(int fd, uint32_t question, uint32_t value) {
  send(fd, [&](Message::Builder m) {
    auto ret = m.initReturn();
    ret.setAnswerId(question);
    ret.initResults().getContent().initAs<Node::NextResults>().setValue(value);
  });
}

void sendFinish(int fd, uint32_t question, bool releaseResultCaps = true) {
  send(fd, [&](Message::Builder m) {
    auto fin = m.initFinish();
    fin.setQuestionId(question);
    fin.setReleaseResultCaps(releaseResultCaps);
  });
}

// True when the target is the given answer, followed by `fields` pointer-field steps.
bool isAnswer(MessageTarget::Reader target, uint32_t question, unsigned fields) {
  if (!target.isPromisedAnswer() || target.getPromisedAnswer().getQuestionId() != question) {
    return false;
  }
  unsigned steps = 0;
  for (auto op: target.getPromisedAnswer().getTransform()) {
    if (op.isNoop()) continue;
    if (!op.isGetPointerField() || op.getGetPointerField() != 0) return false;
    ++steps;
  }
  return steps == fields;
}

uint32_t exportId(CapDescriptor::Reader descriptor) {
  KJ_REQUIRE(descriptor.isSenderHosted() || descriptor.isSenderPromise(),
             "expected an exported capability", static_cast<unsigned>(descriptor.which()));
  return descriptor.isSenderPromise() ? descriptor.getSenderPromise() : descriptor.getSenderHosted();
}

void trace(int fd, Message::Reader m) {
  std::cerr << name(fd) << ": received ";
  switch (m.which()) {
    case Message::BOOTSTRAP: std::cerr << "Bootstrap " << m.getBootstrap().getQuestionId(); break;
    case Message::CALL:
      std::cerr << "Call " << m.getCall().getQuestionId() << " method " << m.getCall().getMethodId();
      break;
    case Message::RETURN:
      std::cerr << "Return " << m.getReturn().getAnswerId() << " kind "
                << static_cast<unsigned>(m.getReturn().which());
      break;
    case Message::FINISH: std::cerr << "Finish " << m.getFinish().getQuestionId(); break;
    case Message::RELEASE: std::cerr << "Release " << m.getRelease().getId(); break;
    case Message::RESOLVE: std::cerr << "Resolve " << m.getResolve().getPromiseId(); break;
    case Message::DISEMBARGO:
      std::cerr << "Disembargo "
                << (m.getDisembargo().getContext().isSenderLoopback() ? "senderLoopback"
                                                                      : "receiverLoopback");
      break;
    case Message::ABORT: std::cerr << "Abort: " << m.getAbort().getReason().cStr(); break;
    default: std::cerr << "message type " << static_cast<unsigned>(m.which());
  }
  std::cerr << '\n';
}

bool atEof(int fd) {
  char byte;
  auto count = recv(fd, &byte, 1, MSG_PEEK);
  KJ_REQUIRE(count >= 0, "recv failed", name(fd));
  return count == 0;
}

// Alice sends a capability through the proxy to Carol and receives it back.
// Each hop then lifts its own embargo. Alice's Disembargo reaches the proxy
// while the proxy is still waiting for Carol to reflect its own.
class TwoHopDisembargo {
public:
  // With `promise`, Alice exports the callback as a promise that she never resolves.
  // With `finishEarly`, she finishes the echo while the calls and the Disembargo
  // that she addressed to its result are still on their way to the callback.
  TwoHopDisembargo(bool promise, bool finishEarly): promise(promise), finishEarly(finishEarly) {}

  void run() {
    send(FRONT, [](Message::Builder m) { m.initBootstrap().setQuestionId(BOOTSTRAP); });
    auto bootstrap = await(BOOTSTRAP);
    KJ_REQUIRE(bootstrap.getContent().isCapability() && bootstrap.getCapTable().size() > 0,
               "null bootstrap");
    auto root = exportId(bootstrap.getCapTable()[0]);
    sendFinish(FRONT, BOOTSTRAP, false);

    sendCall(FRONT, ECHO_Q, ECHO, [&](Call::Builder call) {
      toCap(call, root);
      auto payload = call.getParams();
      capnp::BuilderCapabilityTable caps;
      caps.imbue(payload.getContent()).initAs<Node::EchoParams>().setNode(makeNode(0));
      auto descriptor = payload.initCapTable(1)[0];
      if (promise) descriptor.setSenderPromise(CALLBACK);
      else descriptor.setSenderHosted(CALLBACK);
    });
    sendCall(FRONT, EARLY_Q, NEXT, [](Call::Builder c) { toAnswerNode(c.initTarget(), ECHO_Q); });
    // A proxy that forwards in order has passed the pipelined next on by the
    // time this read comes back, unless it queues that call until echo returns.
    sendCall(FRONT, SYNC_Q, READ, [&](Call::Builder c) { toCap(c, root); });
    KJ_REQUIRE(valueOf(SYNC_Q) == 0, "wrong root value");
    until([&]() { return backEcho != nullptr; });
    std::cerr << "Proxy " << (heldNexts.empty() ? "queues" : "forwarded")
              << " the next pipelined on the unanswered echo\n";

    // Carol reflects the proxy's own export and keeps any pipelined next for now.
    auto reflected = KJ_ASSERT_NONNULL(reflectedExport);
    send(BACK, [&](Message::Builder m) {
      auto ret = m.initReturn();
      ret.setAnswerId(KJ_ASSERT_NONNULL(backEcho));
      ret.setReleaseParamCaps(false);  // Carol keeps the reference for the calls she forwards.
      auto payload = ret.initResults();
      capnp::BuilderCapabilityTable caps;
      caps.imbue(payload.getContent()).initAs<Node::EchoResults>().setNode(makeNode(0));
      payload.initCapTable(1)[0].setReceiverHosted(reflected);
    });
    auto descriptor = KJ_REQUIRE_NONNULL(capField(await(ECHO_Q), 0), "echo returned null");
    bool direct = descriptor.isReceiverHosted();
    if (direct) {
      KJ_REQUIRE(descriptor.getReceiverHosted() == CALLBACK, "wrong reflected export");
    } else {
      exportId(descriptor);  // A forwarding proxy needs no embargo.
      std::cerr << "Echo returned a proxy for the callback\n";
    }

    // A second call takes the old route, then the marker for the direct one.
    sendCall(FRONT, LATE_Q, NEXT, [](Call::Builder c) { toAnswerNode(c.initTarget(), ECHO_Q); });
    if (direct) {
      send(FRONT, [](Message::Builder m) {
        auto embargo = m.initDisembargo();
        toAnswerNode(embargo.initTarget(), ECHO_Q);
        embargo.getContext().setSenderLoopback(EMBARGO);
      });
      embargoSent = true;
    }
    // Everything addressed to the echo result is on the wire. Retiring the answer
    // must not drop any of it. Alice keeps the capability from the Return.
    if (finishEarly) sendFinish(FRONT, ECHO_Q, false);
    // The proxy handles this read after the Disembargo. Its answer shows that
    // the connection survived and that nothing overtook the held call.
    sendCall(FRONT, MARKER_Q, READ, [&](Call::Builder c) { toCap(c, root); });
    KJ_REQUIRE(valueOf(MARKER_Q) == 0, "wrong marker value");
    KJ_REQUIRE(heldNexts.empty() || callbacks == 0,
               "a later call overtook the next that the back holds", callbacks);
    std::cerr << "Proxy " << (proxyEmbargo == nullptr ? "has sent no" : "awaits its own")
              << " Disembargo on the back; releasing the held calls\n";

    released = true;
    releaseBack();
    until([&]() {
      return frontReturns.count(EARLY_Q) && frontReturns.count(LATE_Q) &&
             (!embargoSent || embargoEchoed);
    });
    auto early = valueOf(EARLY_Q), late = valueOf(LATE_Q);
    KJ_REQUIRE(callbacks == 2 && early == 40 && late == 41, "calls reordered", callbacks, early, late);

    sendCall(FRONT, FINAL_Q, READ, [&](Call::Builder c) { toCap(c, root); });
    KJ_REQUIRE(valueOf(FINAL_Q) == 0, "wrong final read");
    if (!finishEarly) sendFinish(FRONT, ECHO_Q);
    for (auto question: {EARLY_Q, SYNC_Q, LATE_Q, MARKER_Q, FINAL_Q}) {
      sendFinish(FRONT, question);
    }
    closing = true;
    KJ_SYSCALL(shutdown(FRONT, SHUT_WR));
    while (!frontClosed || !backClosed) pump();
  }

private:
  static constexpr uint32_t BOOTSTRAP = 0, ECHO_Q = 1, EARLY_Q = 2, SYNC_Q = 3, LATE_Q = 4,
                            MARKER_Q = 5, FINAL_Q = 6, EMBARGO = 99;

  template <typename Done>
  void until(Done done) {
    while (!done()) pump();
  }

  void pump() {
    pollfd fds[2] = {{FRONT, POLLIN, 0}, {BACK, POLLIN, 0}};
    if (frontClosed) fds[0].fd = -1;
    if (backClosed) fds[1].fd = -1;
    KJ_SYSCALL(poll(fds, 2, -1));
    for (auto& entry: fds) {
      if (entry.fd < 0 || entry.revents == 0) continue;
      if (atEof(entry.fd)) {
        KJ_REQUIRE(closing, "adapter disconnected", name(entry.fd));
        (entry.fd == FRONT ? frontClosed : backClosed) = true;
        continue;
      }
      auto message = kj::heap<capnp::StreamFdMessageReader>(entry.fd);
      auto m = message->getRoot<Message>();
      trace(entry.fd, m);
      if (m.isAbort()) {
        KJ_REQUIRE(closing, "adapter aborted the connection", name(entry.fd),
                   m.getAbort().getReason());
      } else if (m.isFinish() || m.isRelease() || m.isResolve()) {
        // Lifetime traffic is not part of this observation.
      } else if (entry.fd == FRONT) {
        onFront(m, kj::mv(message));
      } else {
        onBack(m);
      }
      return;  // One message per turn keeps each stream's handling in arrival order.
    }
  }

  void onFront(Message::Reader m, kj::Own<capnp::MessageReader> message) {
    if (m.isReturn()) {
      auto id = m.getReturn().getAnswerId();
      KJ_REQUIRE(id <= FINAL_Q && !frontReturns.count(id), "unexpected Return", id);
      frontReturns[id] = kj::mv(message);
    } else if (m.isCall()) {
      auto call = m.getCall();
      KJ_REQUIRE(call.getTarget().isImportedCap() && call.getTarget().getImportedCap() == CALLBACK &&
                 call.getInterfaceId() == capnp::typeId<Node>() && call.getMethodId() == NEXT,
                 "expected next on the callback export");
      KJ_REQUIRE(!embargoEchoed, "forwarded call arrived after its Disembargo");
      ++callbacks;
      if (call.getSendResultsTo().isYourself()) {
        redirected[call.getQuestionId()] = counter++;
        send(FRONT, [&](Message::Builder reply) {
          auto ret = reply.initReturn();
          ret.setAnswerId(call.getQuestionId());
          ret.setResultsSentElsewhere();
        });
      } else {
        sendValue(FRONT, call.getQuestionId(), counter++);
      }
    } else if (m.isDisembargo()) {
      auto embargo = m.getDisembargo();
      auto context = embargo.getContext();
      KJ_REQUIRE(embargoSent && !embargoEchoed && context.isReceiverLoopback() &&
                 context.getReceiverLoopback() == EMBARGO, "unexpected Disembargo on the front");
      KJ_REQUIRE(embargo.getTarget().isImportedCap() &&
                 embargo.getTarget().getImportedCap() == CALLBACK,
                 "Disembargo must target the reflected export");
      KJ_REQUIRE(callbacks == 2, "Disembargo overtook forwarded calls", callbacks);
      embargoEchoed = true;
    } else {
      KJ_FAIL_REQUIRE("unexpected message on the front", static_cast<unsigned>(m.which()));
    }
  }

  void onBack(Message::Reader m) {
    if (m.isBootstrap()) {
      KJ_REQUIRE(backBootstrap == nullptr, "second Bootstrap on the back");
      backBootstrap = m.getBootstrap().getQuestionId();
      send(BACK, [&](Message::Builder reply) {
        auto ret = reply.initReturn();
        ret.setAnswerId(m.getBootstrap().getQuestionId());
        auto payload = ret.initResults();
        capnp::BuilderCapabilityTable caps;
        caps.imbue(payload.getContent()).setAs<Node>(makeNode(0));
        payload.initCapTable(1)[0].setSenderHosted(BACK_ROOT);
      });
    } else if (m.isCall()) {
      auto call = m.getCall();
      auto target = call.getTarget();
      KJ_REQUIRE(call.getInterfaceId() == capnp::typeId<Node>(), "unknown interface on the back");
      bool toRoot = (target.isImportedCap() && target.getImportedCap() == BACK_ROOT) ||
                    isAnswer(target, KJ_REQUIRE_NONNULL(backBootstrap, "call before Bootstrap"), 0);
      if (toRoot && call.getMethodId() == READ) {
        sendValue(BACK, call.getQuestionId(), 0);
      } else if (toRoot && call.getMethodId() == ECHO) {
        KJ_REQUIRE(backEcho == nullptr, "second echo on the back");
        backEcho = call.getQuestionId();
        reflectedExport = exportId(
            KJ_REQUIRE_NONNULL(capField(call.getParams(), 0), "echo forwarded a null capability"));
      } else {
        // The echo result is the proxy's own export. Calls on it go back there.
        KJ_REQUIRE(call.getMethodId() == NEXT && backEcho != nullptr &&
                   isAnswer(target, KJ_ASSERT_NONNULL(backEcho), 1),
                   "expected next pipelined on the forwarded echo", call.getMethodId());
        heldNexts.push_back(call.getQuestionId());
        if (released) releaseBack();
      }
    } else if (m.isReturn()) {
      auto ret = m.getReturn();
      auto found = bounced.find(ret.getAnswerId());
      KJ_REQUIRE(found != bounced.end() && ret.isResults(), "unexpected Return on the back");
      sendValue(BACK, found->second,
                ret.getResults().getContent().getAs<Node::NextResults>().getValue());
      sendFinish(BACK, ret.getAnswerId());
      bounced.erase(found);
    } else if (m.isDisembargo()) {
      auto embargo = m.getDisembargo();
      KJ_REQUIRE(embargo.getContext().isSenderLoopback() && proxyEmbargo == nullptr &&
                 backEcho != nullptr && isAnswer(embargo.getTarget(), KJ_ASSERT_NONNULL(backEcho), 1),
                 "unexpected Disembargo on the back");
      proxyEmbargo = embargo.getContext().getSenderLoopback();
      if (released) releaseBack();
    } else {
      KJ_FAIL_REQUIRE("unexpected message on the back", static_cast<unsigned>(m.which()));
    }
  }

  // Send the held calls on to the reflected export, then the proxy's Disembargo.
  void releaseBack() {
    auto target = KJ_ASSERT_NONNULL(reflectedExport);
    for (; !heldNexts.empty(); heldNexts.pop_front()) {
      auto question = nextBackQuestion++;
      bounced[question] = heldNexts.front();
      sendCall(BACK, question, NEXT, [&](Call::Builder c) { toCap(c, target); });
    }
    KJ_IF_MAYBE(id, proxyEmbargo) {
      if (!proxyEmbargoReflected) {
        send(BACK, [&](Message::Builder m) {
          auto embargo = m.initDisembargo();
          embargo.initTarget().setImportedCap(target);
          embargo.getContext().setReceiverLoopback(*id);
        });
        proxyEmbargoReflected = true;
      }
    }
  }

  Payload::Reader await(uint32_t question) {
    until([&]() { return frontReturns.count(question) > 0; });
    auto ret = frontReturns[question]->getRoot<Message>().getReturn();
    if (ret.isException()) {
      KJ_FAIL_REQUIRE("call failed", question, ret.getException().getReason());
    }
    KJ_REQUIRE(ret.isResults(), "expected results", question, static_cast<unsigned>(ret.which()));
    return ret.getResults();
  }

  uint32_t valueOf(uint32_t question) {
    until([&]() { return frontReturns.count(question) > 0; });
    auto ret = frontReturns[question]->getRoot<Message>().getReturn();
    if (ret.isTakeFromOtherQuestion()) {
      auto found = redirected.find(ret.getTakeFromOtherQuestion());
      KJ_REQUIRE(found != redirected.end(), "unknown redirected question");
      return found->second;
    }
    return await(question).getContent().getAs<Node::NextResults>().getValue();
  }

  std::map<uint32_t, kj::Own<capnp::MessageReader>> frontReturns;
  std::map<uint32_t, uint32_t> redirected;  // Proxy question -> value sent elsewhere.
  std::map<uint32_t, uint32_t> bounced;     // Back question of ours -> proxy question it answers.
  std::deque<uint32_t> heldNexts;          // Proxy questions on the back, in arrival order.
  kj::Maybe<uint32_t> backBootstrap, backEcho, reflectedExport, proxyEmbargo;
  uint32_t counter = 40, nextBackQuestion = 1;
  unsigned callbacks = 0;
  bool embargoSent = false, embargoEchoed = false, released = false, proxyEmbargoReflected = false;
  bool closing = false, frontClosed = false, backClosed = false;
  const bool promise, finishEarly;
};
}  // namespace

void runWireProxy(PeerMode mode) {
  KJ_REQUIRE(mode == PeerMode::PROXY_DISEMBARGO || mode == PeerMode::PROXY_DISEMBARGO_PROMISE ||
             mode == PeerMode::PROXY_DISEMBARGO_FINISH, "not a proxy schedule");
  TwoHopDisembargo(mode == PeerMode::PROXY_DISEMBARGO_PROMISE,
                   mode == PeerMode::PROXY_DISEMBARGO_FINISH).run();
}
