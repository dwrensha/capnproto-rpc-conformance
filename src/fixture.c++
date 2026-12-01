#include "fixture.h"
#include <capnp/rpc-twoparty.h>
#include <kj/debug.h>
#include <fstream>
#include <sstream>
#include <stdexcept>

namespace {
class NodeImpl final: public Node::Server {
public:
  explicit NodeImpl(uint32_t value): value(value) {}
  kj::Promise<void> branch(BranchContext ctx) override {
    auto digit = ctx.getParams().getDigit();
    if (digit != 255) {
      ctx.getResults().setChild(kj::heap<NodeImpl>(value * 10u + digit));
    }
    return kj::READY_NOW;
  }
  kj::Promise<void> read(ReadContext ctx) override {
    ctx.getResults().setValue(value);
    return kj::READY_NOW;
  }
private:
  uint32_t value;
};
}  // namespace

Scenario loadScenario(const char* path) {
  std::ifstream input(path);
  Scenario scenario;
  std::getline(input, scenario.role);
  if (scenario.role != "caller" && scenario.role != "callee") {
    throw std::runtime_error("expected caller or callee role in " + std::string(path));
  }
  unsigned slots = 1;
  std::string line;
  while (std::getline(input, line)) {
    std::istringstream fields(line);
    std::string op, extra;
    unsigned source;
    uint32_t arg = 0;
    fields >> op;
    if (op == "sync" && !(fields >> extra)) {
      scenario.steps.push_back({Operation::SYNC, 0, 0});
      continue;
    }
    if (!(fields >> source) || source >= slots ||
        (op != "reject" && !(fields >> arg)) || fields >> extra) {
      throw std::runtime_error("invalid case instruction: " + line);
    }
    if (op == "branch" && arg <= 255) {
      scenario.steps.push_back({Operation::BRANCH, source, arg});
      ++slots;
    } else if (op == "read" || op == "reject") {
      scenario.steps.push_back({op == "read" ? Operation::READ : Operation::REJECT, source, arg});
    } else {
      throw std::runtime_error("unknown instruction or invalid argument: " + line);
    }
  }
  return scenario;
}

void runClient(const Scenario& scenario, kj::AsyncIoStream& stream, kj::WaitScope& wait) {
  capnp::TwoPartyClient rpc(stream);
  std::vector<Node::Client> nodes;
  nodes.push_back(rpc.bootstrap().castAs<Node>());
  std::vector<capnp::RemotePromise<Node::BranchResults>> pendingBranches;
  std::vector<kj::Promise<void>> checks;
  auto sync = [&]() {
    for (auto& check: checks) check.wait(wait);
    for (auto& branch: pendingBranches) branch.wait(wait);
    checks.clear();
    pendingBranches.clear();
  };
  for (auto step: scenario.steps) {
    if (step.op == Operation::SYNC) {
      sync();
      continue;
    }
    auto& node = nodes.at(step.source);
    if (step.op == Operation::BRANCH) {
      auto req = node.branchRequest();
      req.setDigit(step.arg);
      auto promise = req.send();
      nodes.push_back(promise.getChild());
      pendingBranches.push_back(kj::mv(promise));
    } else {
      checks.push_back(node.readRequest().send().then([step](auto response) {
        KJ_REQUIRE(step.op == Operation::READ, "read unexpectedly succeeded", step.source);
        KJ_REQUIRE(response.getValue() == step.arg, "read returned wrong value",
                   step.source, response.getValue(), step.arg);
      }, [step](kj::Exception&& error) {
        if (step.op != Operation::REJECT) kj::throwRecoverableException(kj::mv(error));
      }));
    }
  }
  sync();
}

void runServer(kj::AsyncIoStream& stream, kj::WaitScope& wait) {
  capnp::TwoPartyServer server(kj::heap<NodeImpl>(0));
  server.accept(stream).wait(wait);
}
