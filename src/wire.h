#pragma once
#include <capnp/rpc.capnp.h>
#include <capnp/serialize.h>
#include <optional>
#include <unistd.h>

namespace wire {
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

void checkTarget(MessageTarget::Reader target, uint32_t parent, bool root);
kj::Own<capnp::StreamFdMessageReader> receiveCall(std::optional<uint32_t>& bootstrap);
// begin returns pending promise export 1 and destination export 3.
uint32_t receiveBegin(std::optional<uint32_t>& bootstrap);
// Descriptor selected by the capability in the given pointer field of the
// payload's content struct, or nothing when that field is null.
kj::Maybe<capnp::rpc::CapDescriptor::Reader> capField(Payload::Reader payload, unsigned field);
void finish(uint32_t question, bool releaseResultCaps = true);
void release(uint32_t id, uint32_t count);
void shutdownWrites();
}  // namespace wire
