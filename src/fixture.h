#pragma once
#include "schema/conformance.capnp.h"
#include <kj/async-io.h>
#include <string>
#include <vector>

enum class Operation { BRANCH, READ, REJECT, SYNC, LOCAL, ECHO, NEXT, INVOKE, AWAIT, UNKNOWN, UNKNOWN_CHILD, BEGIN, ADVANCE, STREAM_BATCH, DISCARD_ECHO, ECHO_NEXT, REFLECT_ECHO };
struct Step {
  Operation op;
  uint32_t source = 0;
  uint32_t arg = 0;
  uint32_t expected = 0;
};
enum class PeerMode { CLIENT, GATED_CHAIN, LOOPBACK, REVERSE_RETURNS, REUSE_QUESTIONS, DISCONNECT, RELEASE_ALIASES, RESOLVE, FINISH_PARENT, FINISH_CROSSING, REDIRECT, TRIBBLE, TRIBBLE_RESOLVE,
  ABORT, CALLBACK_ALIASES, UNKNOWN_INTERFACE, UNIMPLEMENTED_MESSAGE, CAP_DESCRIPTORS, ENCODING,
  RELEASE_PARAMS, CANCEL_CALLBACK, DISCONNECT_CALLBACK, DISEMBARGO, RESOLVE_EXPORT, RELEASE_PROMISE,
  TAKE_FROM_OTHER, REDIRECT_EXCEPTION,
  CONCURRENT_CALLS, NO_FINISH, EXCEPTION_TYPES, PROXY_DISEMBARGO, PROXY_DISEMBARGO_PROMISE,
  PROXY_DISEMBARGO_FINISH };
struct Scenario {
  PeerMode peer;
  std::vector<Step> steps;
};

Scenario loadScenario(const char* path);
Node::Client makeNode(uint32_t value);
void runClient(const Scenario& scenario, kj::AsyncIoStream& stream, kj::WaitScope& wait);
void runServer(kj::AsyncIoStream& stream, kj::WaitScope& wait);
void runTribbleServer(PeerMode mode);
void runWireCallee(PeerMode mode);
void runWireProxy(PeerMode mode);
// Serve the bootstrap capability of the back connection on the front one.
void runProxy(kj::AsyncIoStream& front, kj::AsyncIoStream& back, kj::WaitScope& wait);
void runRedirectServer(kj::AsyncIoStream& stream, kj::WaitScope& wait);
void runLoopbackServer(kj::AsyncIoStream& stream, kj::WaitScope& wait);
