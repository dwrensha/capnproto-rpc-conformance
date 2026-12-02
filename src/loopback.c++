#include "fixture.h"
#include <capnp/rpc-twoparty.h>
#include <capnp/rpc.capnp.h>
#include <capnp/serialize-async.h>
#include <kj/debug.h>
#include <deque>
#include <iostream>
#include <optional>

namespace {
using capnp::rpc::Message;
using Incoming = kj::Maybe<capnp::MessageReaderAndFds>;

// Delay delivery on the adapter -> server direction only. The ordinary RPC server
// handles forwarding, reference counts, and either peer's choice of routing.
class EchoGate final: public capnp::MessageStream {
public:
  enum class Schedule { LOOPBACK, REDIRECT };
  EchoGate(kj::AsyncIoStream& socket, Schedule schedule): schedule(schedule), wire(socket) {}

  kj::Promise<Incoming> tryReadMessage(kj::ArrayPtr<kj::AutoCloseFd>, capnp::ReaderOptions options,
                                      kj::ArrayPtr<capnp::word>) override {
    if (opened() && !held.empty()) return pop();
    // Each held message must own its storage. This transport carries no descriptors.
    return wire.tryReadMessage(nullptr, options).then([this, options](Incoming incoming)
        -> kj::Promise<Incoming> {
      KJ_IF_MAYBE(item, incoming) {
        auto msg = item->reader->getRoot<Message>();
        if (msg.isReturn() && msg.getReturn().isResultsSentElsewhere() &&
            redirectQuestion == msg.getReturn().getAnswerId()) {
          acknowledged = true;
        }
        if (opened()) return kj::mv(incoming);
        if (stage == Stage::BEFORE_ECHO) {
          if (!isNodeCall(msg, 3)) return kj::mv(incoming);
          echoQuestion = msg.getCall().getQuestionId();
          stage = Stage::NEED_PIPELINE;
        } else if (stage == Stage::NEED_PIPELINE && isNodeCall(msg, 2)) {
          auto target = msg.getCall().getTarget();
          KJ_REQUIRE(target.isPromisedAnswer() &&
                     target.getPromisedAnswer().getQuestionId() == echoQuestion,
                     "early next must target echo's promised answer");
          if (schedule == Schedule::LOOPBACK) {
            stage = Stage::NEED_MARKER;
            std::cerr << "Releasing echo; holding forwarded calls until root read\n";
          } else {
            stage = Stage::OPEN;
          }
          held.push_back(kj::mv(*item));
          return pop();
        } else if (stage == Stage::NEED_MARKER && isNodeCall(msg, 1)) {
          stage = Stage::OPEN;
          std::cerr << "Root read arrived; releasing " << held.size() + 1
                    << " queued frames in arrival order\n";
        }
        held.push_back(kj::mv(*item));
        if (opened()) return pop();
        return tryReadMessage(nullptr, options, nullptr);
      }
      return Incoming(nullptr);
    });
  }

  kj::Promise<void> writeMessage(kj::ArrayPtr<const int> fds,
      kj::ArrayPtr<const kj::ArrayPtr<const capnp::word>> segments) override {
    observeOutgoing(segments);
    return wire.writeMessage(fds, segments);
  }

  kj::Promise<void> writeMessages(
      kj::ArrayPtr<kj::ArrayPtr<const kj::ArrayPtr<const capnp::word>>> messages) override {
    for (auto segments: messages) observeOutgoing(segments);
    return wire.writeMessages(messages);
  }

  kj::Maybe<int> getSendBufferSize() override { return wire.getSendBufferSize(); }
  kj::Promise<void> end() override { return wire.end(); }
  bool opened() const { return stage == Stage::OPEN; }

  bool completedRedirect() const { return opened() && claimed && acknowledged; }

private:
  void observeOutgoing(kj::ArrayPtr<const kj::ArrayPtr<const capnp::word>> segments) {
    capnp::SegmentArrayMessageReader reader(segments);
    auto msg = reader.getRoot<Message>();
    if (schedule == Schedule::REDIRECT && isNodeCall(msg, 3) &&
        msg.getCall().getSendResultsTo().isYourself()) {
      redirectQuestion = msg.getCall().getQuestionId();
    }
    if (msg.isReturn() && msg.getReturn().isTakeFromOtherQuestion()) {
      auto reply = msg.getReturn();
      if (reply.getAnswerId() == echoQuestion && redirectQuestion == reply.getTakeFromOtherQuestion()) {
        claimed = true;
      }
      std::cerr << "Return for question " << reply.getAnswerId()
                << " redirects to question " << reply.getTakeFromOtherQuestion() << "\n";
    }
  }

  static bool isNodeCall(Message::Reader message, uint16_t method) {
    return message.isCall() && message.getCall().getInterfaceId() == capnp::typeId<Node>() &&
        message.getCall().getMethodId() == method;
  }

  Incoming pop() {
    auto next = kj::mv(held.front());
    held.pop_front();
    return kj::mv(next);
  }

  enum class Stage { BEFORE_ECHO, NEED_PIPELINE, NEED_MARKER, OPEN };
  Schedule schedule;
  std::optional<uint32_t> redirectQuestion;
  bool claimed = false;
  bool acknowledged = false;
  Stage stage = Stage::BEFORE_ECHO;
  uint32_t echoQuestion = 0;
  capnp::AsyncIoMessageStream wire;
  std::deque<capnp::MessageReaderAndFds> held;
};

// The first invoke registers a callback and calls it once. Tail-calling its
// echo(root) makes the redirected result point to this peer's own root.
class RedirectRoot final: public Node::Server {
  Node::Client callback = nullptr;
  uint32_t counter = 0;
  kj::Promise<void> invoke(InvokeContext ctx) override {
    callback = ctx.getParams().getNode();
    return callback.nextRequest().send().then([ctx = kj::mv(ctx)](auto response) mutable {
      ctx.getResults().setValue(response.getValue());
    });
  }
  kj::Promise<void> echo(EchoContext ctx) override {
    auto req = callback.echoRequest();
    req.setNode(ctx.getParams().getNode());
    return ctx.tailCall(kj::mv(req));
  }
  kj::Promise<void> next(NextContext ctx) override {
    ctx.getResults().setValue(counter++);
    return kj::READY_NOW;
  }
};
}  // namespace

void runLoopbackServer(kj::AsyncIoStream& stream, kj::WaitScope& wait) {
  EchoGate gate(stream, EchoGate::Schedule::LOOPBACK);
  capnp::TwoPartyVatNetwork network(gate, capnp::rpc::twoparty::Side::SERVER);
  auto rpc = capnp::makeRpcServer(network, makeNode(0));
  network.onDisconnect().wait(wait);
  KJ_REQUIRE(gate.opened(), "disconnected before completing the loopback schedule");
}

void runRedirectServer(kj::AsyncIoStream& stream, kj::WaitScope& wait) {
  EchoGate gate(stream, EchoGate::Schedule::REDIRECT);
  capnp::TwoPartyVatNetwork network(gate, capnp::rpc::twoparty::Side::SERVER);
  auto rpc = capnp::makeRpcServer(network, Node::Client(kj::heap<RedirectRoot>()));
  network.onDisconnect().wait(wait);
  KJ_REQUIRE(gate.completedRedirect(), "expected matching redirected echo and resultsSentElsewhere");
}
