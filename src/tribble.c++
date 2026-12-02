#include "fixture.h"
#include "wire.h"
#include <kj/debug.h>
#include <iostream>
#include <map>

namespace {
using namespace wire;

// Read the capability pointer through a table that records the index selected
// by the schema accessor. The argument can occupy any slot in the wire table.
class EchoArgumentTable final: public capnp::_::CapTableReader {
public:
  capnp::rpc::CapDescriptor::Reader descriptor(Payload::Reader params) {
    auto pointer = capnp::_::PointerHelpers<capnp::AnyPointer>::getInternalReader(params.getContent());
    capnp::AnyPointer::Reader(pointer.imbue(this)).getAs<Node::EchoParams>().getNode();
    auto caps = params.getCapTable();
    KJ_REQUIRE(index.has_value() && *index < caps.size(), "missing echo argument");
    return caps[*index];
  }
private:
  std::optional<uint> index;
  kj::Maybe<kj::Own<capnp::ClientHook>> extractCap(uint i) override {
    index = i;
    return capnp::ClientHook::from(makeNode(0));
  }
};

// A capability may be addressed by its export ID or by the corresponding answer field.
struct Target {
  uint32_t exportId;
  uint32_t question;
  std::optional<uint16_t> field;

  bool matches(capnp::rpc::PromisedAnswer::Reader a) const {
    if (a.getQuestionId() != question) return false;
    auto remaining = field;
    for (auto op: a.getTransform()) {
      if (op.isNoop()) continue;
      if (!remaining || !op.isGetPointerField() || op.getGetPointerField() != *remaining) return false;
      remaining.reset();
    }
    return !remaining;
  }
  bool matches(MessageTarget::Reader t) const {
    if (t.isImportedCap()) return t.getImportedCap() == exportId;
    return t.isPromisedAnswer() && matches(t.getPromisedAnswer());
  }
};

// Calls on the old route still go through the caller's original export after reflection.
class ReflectedEcho {
public:
  ReflectedEcho(uint32_t bootstrap, uint32_t echo, uint32_t exported, bool promise,
                Target destination, std::optional<Target> pending)
      : bootstrap(bootstrap), echo(echo), exported(exported), promise(promise),
        destination(destination), pending(pending), initial(pending ? 40 : 0), counter(initial) {}

  void run() {
    kj::FdInputStream fd(STDIN_FILENO);
    kj::BufferedInputStreamWrapper input(fd);
    while (input.tryGetReadBuffer().size()) {
      capnp::InputStreamMessageReader incoming(input);
      auto m = incoming.getRoot<Message>();
      if (m.isCall()) call(m.getCall());
      else if (m.isResolve()) resolve(m.getResolve());
      else if (m.isDisembargo()) disembargo(m.getDisembargo());
      else if (m.isReturn()) returned(m.getReturn());
      else if (m.isFinish()) redirected.erase(m.getFinish().getQuestionId());
      else if (m.isRelease()) continue;
      else if (m.isAbort()) break;
      else KJ_FAIL_REQUIRE("unexpected message", static_cast<unsigned>(m.which()));

      // A senderHosted proxy can keep forwarding without ever sending Resolve.
      if (!reflected && early && (!promise || resolved) && (!pending || advance)) reflect();
    }
    KJ_REQUIRE(earlyValue.has_value(), "missing early pipeline result");
    KJ_REQUIRE(*earlyValue == initial, "wrong first next result", initial);
    KJ_REQUIRE(open && counter == initial + 3 && callbacks.empty(),
               "incomplete reflected-promise schedule", counter);
  }

private:
  uint32_t bootstrap, echo, exported;
  bool promise, resolved = false, reflected = false, open = false;
  Target destination;
  std::optional<Target> pending;  // Present when we resolve an imported promise explicitly.
  std::optional<uint32_t> early, earlyValue, advance;
  std::vector<kj::Own<capnp::MallocMessageBuilder>> held;
  std::map<uint32_t, uint32_t> callbacks;  // Bob's callback question -> Alice's next question
  std::map<uint32_t, uint32_t> redirected;  // results of optional sendResultsTo.yourself calls
  uint32_t nextQuestion = 0;
  const uint32_t initial;
  uint32_t counter;

  bool oldRoute(MessageTarget::Reader target) const {
    if (pending) return pending->matches(target);
    return target.isPromisedAnswer() && Target{0, echo, 0}.matches(target.getPromisedAnswer());
  }

  template <typename Fill>
  void emit(Fill fill) {
    if (open) return sendMessage(fill);
    auto frame = kj::heap<capnp::MallocMessageBuilder>();
    fill(frame->initRoot<Message>());
    held.push_back(kj::mv(frame));
  }

  void resolve(capnp::rpc::Resolve::Reader r) {
    KJ_REQUIRE(promise && !resolved && r.getPromiseId() == exported && r.isCap(), "wrong Resolve");
    auto dest = r.getCap();
    if (dest.isReceiverAnswer()) {
      KJ_REQUIRE(destination.matches(dest.getReceiverAnswer()), "wrong resolution");
    } else {
      KJ_REQUIRE(dest.isReceiverHosted() && dest.getReceiverHosted() == destination.exportId, "wrong resolution");
    }
    resolved = true;
  }

  void reflect() {
    // Return the original export to Alice before forwarding the early call to it.
    sendMessage([&](Message::Builder m) {
      auto ret = m.initReturn();
      ret.setAnswerId(echo);
      ret.setReleaseParamCaps(false);  // Keep P live for forwarding until disconnect.
      auto payload = ret.initResults();
      capnp::BuilderCapabilityTable caps;
      caps.imbue(payload.getContent()).initAs<Node::EchoResults>().setNode(makeNode(0));
      payload.initCapTable(1)[0].setReceiverHosted(exported);
    });
    if (pending) {
      // Settle the live imported promise before advance() lets the caller issue its late next.
      sendMessage([&](Message::Builder m) {
        auto r = m.initResolve();
        r.setPromiseId(pending->exportId);
        r.initCap().setReceiverHosted(exported);
      });
      std::cerr << "Resolved the imported promise to receiverHosted before acknowledging advance\n";
      sendResults(*advance, [](Payload::Builder p) { p.getContent().initAs<Node::AdvanceResults>(); });
    }
    reflected = true;
    std::cerr << "Reflected receiverHosted after holding " << (promise ? "Resolve and " : "")
              << "the early next\n";
    forward(*early);
  }

  void forward(uint32_t id) {
    auto q = nextQuestion++;
    callbacks.emplace(q, id);
    emit([&](Message::Builder m) {
      auto c = m.initCall();
      c.setQuestionId(q);
      c.initTarget().setImportedCap(exported);
      c.setInterfaceId(capnp::typeId<Node>());
      c.setMethodId(2);
      c.initParams().getContent().initAs<Node::NextParams>();
    });
  }

  void result(uint32_t id, uint32_t value) {
    emit([&](Message::Builder m) {
      auto ret = m.initReturn();
      ret.setAnswerId(id);
      ret.initResults().getContent().initAs<Node::NextResults>().setValue(value);
    });
  }

  void call(capnp::rpc::Call::Reader c) {
    KJ_REQUIRE(c.getInterfaceId() == capnp::typeId<Node>());
    auto id = c.getQuestionId();
    auto target = c.getTarget();
    if (c.getMethodId() == 1) {
      checkTarget(target, bootstrap, true);
      KJ_REQUIRE(reflected && !open && c.getSendResultsTo().isCaller(), "unexpected release marker");
      open = true;
      for (auto& frame: held) capnp::writeMessageToFd(STDOUT_FILENO, *frame);
      held.clear();
      sendResults(id, [](Payload::Builder p) { p.getContent().initAs<Node::ReadResults>(); });
      std::cerr << "Released callback traffic after late-call marker\n";
      return;
    }
    if (c.getMethodId() == 6) {
      checkTarget(target, bootstrap, true);
      KJ_REQUIRE(pending.has_value() && !advance && c.getSendResultsTo().isCaller());
      KJ_REQUIRE(c.getParams().getContent().getAs<Node::AdvanceParams>().getStage() == Node::Stage::FULFILL);
      advance = id;
      return;
    }
    KJ_REQUIRE(c.getMethodId() == 2, "expected next");
    if (oldRoute(target)) {
      KJ_REQUIRE(c.getSendResultsTo().isCaller());
      if (reflected) {
        forward(id);
      } else {
        KJ_REQUIRE(!early, "unexpected second early call");
        early = id;
      }
      return;
    }
    KJ_REQUIRE(destination.matches(target), "expected next on the destination");
    KJ_REQUIRE(reflected, "early next bypassed the pending capability");
    auto value = counter++;
    if (!open) std::cerr << "Destination next arrived before the early callback was released and received "
                         << value << '\n';
    KJ_REQUIRE(value < initial + 3, "extra next on the destination", id);
    if (c.getSendResultsTo().isYourself()) {
      // Alice may tail-call back to Bob when forwarding an ordinary callback.
      redirected.emplace(id, value);
      emit([&](Message::Builder m) {
        auto r = m.initReturn();
        r.setAnswerId(id);
        r.setResultsSentElsewhere();
      });
    } else {
      KJ_REQUIRE(c.getSendResultsTo().isCaller());
      result(id, value);
    }
  }

  void disembargo(capnp::rpc::Disembargo::Reader d) {
    KJ_REQUIRE(reflected && d.getContext().isSenderLoopback(), "unexpected Disembargo");
    KJ_REQUIRE(oldRoute(d.getTarget()), "wrong Disembargo target");
    auto id = d.getContext().getSenderLoopback();
    emit([&](Message::Builder m) {
      auto reply = m.initDisembargo();
      reply.initTarget().setImportedCap(exported);
      reply.initContext().setReceiverLoopback(id);
    });
  }

  void returned(capnp::rpc::Return::Reader r) {
    auto q = r.getAnswerId();
    auto callback = callbacks.find(q);
    KJ_REQUIRE(open && callback != callbacks.end(), "unexpected callback Return", q);
    uint32_t value;
    if (r.isTakeFromOtherQuestion()) {
      auto found = redirected.find(r.getTakeFromOtherQuestion());
      KJ_REQUIRE(found != redirected.end(), "unknown redirected callback");
      value = found->second;
      redirected.erase(found);
    } else {
      KJ_REQUIRE(r.isResults(), "forwarded next failed", q);
      value = r.getResults().getContent().getAs<Node::NextResults>().getValue();
    }
    if (q == 0) {  // The first callback carries the next issued before reflection.
      earlyValue = value;
      std::cerr << "Early next received " << value << " (expected " << initial << ")\n";
    }
    result(callback->second, value);
    callbacks.erase(callback);
    sendMessage([&](Message::Builder m) { m.initFinish().setQuestionId(q); });
  }
};
}  // namespace

void runTribbleServer(PeerMode mode) {
  using namespace wire;
  std::optional<uint32_t> bootstrap;
  std::optional<Target> pending;
  Target destination{};
  if (mode == PeerMode::TRIBBLE_RESOLVE) {
    auto begin = receiveBegin(bootstrap);
    pending = Target{1, begin, 0};
    destination = Target{3, begin, 1};
  }
  uint32_t echo, exported;
  bool promise;
  {
    auto incoming = receiveCall(bootstrap);
    auto c = incoming->getRoot<Message>().getCall();
    if (!pending) destination = Target{0, *bootstrap, std::nullopt};
    KJ_REQUIRE(destination.matches(c.getTarget()), "wrong echo destination");
    KJ_REQUIRE(c.getMethodId() == 3, "expected echo");
    echo = c.getQuestionId();
    auto cap = EchoArgumentTable().descriptor(c.getParams());
    promise = cap.isSenderPromise();
    KJ_REQUIRE(promise || cap.isSenderHosted(), "expected caller-owned echo argument");
    exported = promise ? cap.getSenderPromise() : cap.getSenderHosted();
  }
  {
    auto incoming = receiveCall(bootstrap);
    auto c = incoming->getRoot<Message>().getCall();
    checkTarget(c.getTarget(), *bootstrap, true);
    KJ_REQUIRE(c.getMethodId() == 1, "expected marker before local fulfillment");
    sendResults(c.getQuestionId(), [](Payload::Builder p) { p.getContent().initAs<Node::ReadResults>(); });
  }
  ReflectedEcho(*bootstrap, echo, exported, promise, destination, pending).run();
}
