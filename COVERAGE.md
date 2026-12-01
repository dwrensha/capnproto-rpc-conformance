# RPC coverage ledger

## Executable in version 0.2

| Case | Adapter role | Rule and observable |
| --- | --- | --- |
| caller-chain | Caller | An unanswered branch may be targeted through the child field of its promised answer. Two such hops and their final read must reach the peer while both branch results are held. The client checks the returned value 47. |
| callee-chain | Callee | Deliver a dependent call through two promised child fields. The leaf with path 4,7 returns 47. |
| callee-siblings | Callee | Resolve independent children of a shared promised parent to their respective objects. Reads of two siblings and their parent yield 82, 83, and 8. |
| callee-null | Callee | A call pipelined on a null result fails. After observing that failure, the caller can still use the root on the same connection. |
| callee-callback | Callee | Two outstanding invoke calls carry the same caller-hosted Node. Each calls back once. The returned values are 40 and 41, and the caller then observes 42 on its original Node. |
| callee-promised-argument | Callee | Pass a promised echo result as a capability argument before awaiting it. The callee invokes the intended callback, advancing the original Node’s counter exactly once. |
| callee-loopback-order | Callee | Echo a caller-hosted capability. Four calls via the same pipeline reference, issued on either side of echo completion, receive consecutive values and advance the original counter. |
| caller-loopback-order | Caller | The peer holds the early calls across the echo return. Later calls on the same reference must preserve delivery order. After the root-read marker, the peer drains the buffered messages in order. |

The normative wire definitions for these cases are Bootstrap, Call.target, PromisedAnswer.transform, Return, Payload, CapDescriptor and the delivery-order rule in Disembargo. [Protocol schema](https://github.com/capnproto/capnproto/blob/5f160ba386e6de2d72f98b0c8f3f3197653b04a9/c%2B%2B/src/capnp/rpc.capnp)

## Regression provenance

| Upstream evidence | Connection to this suite | Verification status |
| --- | --- | --- |
| [Go chained pipeline fix #605](https://github.com/capnproto/go-capnp/pull/605) | Motivates the two-hop and sibling cases. These probe routing through multiple unresolved results. | Related coverage. Checking the upstream regression against affected and fixed Go versions is open. |
| [Rust pipelining on null, v0.7.1](https://github.com/capnproto/capnproto-rust/blob/master/capnp-rpc/CHANGELOG.md) | Motivates callee-null. Its oracle uses call failure and continued connection usability. | Runs against modern C++ and Rust. Historical version comparison is open. |
| [Rust embargo ordering test](https://github.com/capnproto/capnproto-rust/blob/capnp-rpc-v0.28.1/capnp-rpc/test/test.rs#L848) | Motivates using a sequence counter through an echoed local capability before and after the echo returns. | The gated case catches a deliberately premature switch to the original local reference. |
| Rust capnp-rpc 0.28.1 redirected call completion | caller-loopback-order exercises C++ forwarding a pipelined call back to the Rust caller. | Confirmed for the released crate against C++ 1.1.0. See the observations below. |

## Observed interoperability results

C++ 1.1.0 passed all eight cases. The pinned Rust adapter passed seven. In caller-loopback-order the gate opened and delivered the early calls. C++ sent the calls back with `sendResultsTo.yourself` and used `takeFromOtherQuestion` to redirect their results. Rust’s application waited for those results until the deadline. This is the forwarding sequence described in the protocol schema’s `sendResultsTo.yourself` documentation.

The same Rust caller and workload also timed out against an ordinary C++ server with the gate removed and completed against an ordinary Rust server. In a temporary build of capnp-rpc 0.28.1, scheduling the redirected incoming call’s completion future the same way as an ordinary incoming call changed the suite result to eight passes. The published crate schedules that future only in the ordinary-call branch. The suite’s Rust adapter still uses the published crate. The experiment establishes the cause of the timeout and leaves full lifecycle behavior, including cancellation and completion acknowledgments, for a runtime fix to verify. [Rust incoming-call handler](https://github.com/capnproto/capnproto-rust/blob/capnp-rpc-v0.28.1/capnp-rpc/src/rpc.rs#L1094)

## Open coverage

| Protocol area | Candidate observation |
| --- | --- |
| Bootstrap and ordinary calls | Several simultaneous questions receive their own results even when answered in reverse order. An unknown method leaves other calls usable. |
| Callbacks and cap tables | Retain a callback across separate calls and verify independent lifetimes when one of several aliases is released. |
| Promises and Resolve | Calls queued across a promise resolving to another promise reach the final object once and in order. A rejection reaches every dependent call. |
| Embargo and path shortening | Exercise promise rejection during path shortening and independent traffic on an unrelated capability. |
| Finish, Release, and lifetime | Finishing one question or releasing one alias leaves independently retained references callable. Exercise both legal orderings of Finish crossing Return. |
| Tail calls | Results redirected to another question satisfy the original caller, including calls pipelined on its results. |
| Shutdown | Outstanding calls and callbacks settle on disconnect. Unrelated connections continue to work. |
| Streaming | A later non-streaming read observes the effects of preceding streaming writes. |
| Persistence and multi-vat profiles | Restore a saved capability across connections. Exercise three-party handoff with each vat under test and check delivery across the handoff. Define the transport profile for each case. |

When adding a historical case, record the upstream issue or commit, the externally observable rule, the affected role, and the versions actually tested. Define gates at message or application events so the schedule can be replayed. Keep optional optimizations and profile-specific behavior explicit in the case definition.
