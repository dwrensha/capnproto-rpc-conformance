# RPC coverage ledger

## Executable in version 0.4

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
| caller-reverse-returns | Caller | Four outstanding calls on the same Node return distinct counter values. The peer sends the replies in reverse order. Each call must still yield its own value, and the next batch must observe counter 4. |
| caller-interleaved-exception | Caller | Of two adjacent reads on the same Node, one succeeds and one fails. The peer reverses the entire batch. Each read and the surrounding counter calls must receive their own outcomes, and subsequent calls must succeed. |
| callee-question-id-reuse | Callee | After Return and Finish, the peer reuses the same two IDs for a new branch and pipelined read. The reads must reach children 4, 7, and 2 in successive rounds. |
| callee-unknown-method | Callee | A call to an unknown Node method must return an unimplemented exception. A concurrent counter call and a call issued after the exception must both succeed on the same connection. |
| callee-failed-pipeline | Callee | Two reads are pipelined on the child result of an unimplemented method. Both must fail, a later read through the same reference must also fail, and independent root calls must advance its counter. |
| caller-disconnect | Caller | After a successful root read, the wire peer disconnects with three reads outstanding. All three must fail before the deadline. A subsequent read on the existing root reference must also fail. |
| callee-release-aliases | Callee | Finish three bootstrap questions while retaining their capabilities. Release two references, aggregating the count when they share an export ID. The third must still reach the same root and observe its counter. |

The normative wire definitions for these cases are Bootstrap, Call.target, PromisedAnswer.transform, Return, Finish, Release, Exception.Type, Payload, CapDescriptor and the delivery-order rule in Disembargo. [Protocol schema](https://github.com/capnproto/capnproto/blob/5f160ba386e6de2d72f98b0c8f3f3197653b04a9/c%2B%2B/src/capnp/rpc.capnp)

## Regression provenance

| Upstream evidence | Connection to this suite | Verification status |
| --- | --- | --- |
| [Go chained pipeline fix #605](https://github.com/capnproto/go-capnp/pull/605) | Motivates the two-hop and sibling cases. These probe routing through multiple unresolved results. | Related coverage. Checking the upstream regression against affected and fixed Go versions is open. |
| [Rust pipelining on null, v0.7.1](https://github.com/capnproto/capnproto-rust/blob/master/capnp-rpc/CHANGELOG.md) | Motivates callee-null. Its oracle uses call failure and continued connection usability. | Runs against modern C++ and Rust. Historical version comparison is open. |
| [Rust embargo ordering test](https://github.com/capnproto/capnproto-rust/blob/capnp-rpc-v0.28.1/capnp-rpc/test/test.rs#L848) | Motivates using a sequence counter through an echoed local capability before and after the echo returns. | The gated case catches a deliberately premature switch to the original local reference. |
| [Rust redirected-call fix](https://github.com/capnproto/capnproto-rust/commit/284df7a0ce27932598d8dc6a8b0e15a6c2c7bcf1) | `caller-loopback-order` exercises C++ forwarding a pipelined call back to the Rust caller. | Verified against C++ 1.1.0 with the published Rust crates. The case timed out on 0.28.1 and passed on 0.28.2. |

## Observed interoperability results

| Adapter tested against the C++ 1.1.0 peer | Suite 0.2 | Suite 0.3 | Suite 0.4 | `caller-loopback-order` |
| --- | --- | --- | --- | --- |
| C++ 1.1.0 | 8/8 | 12/12 | 15/15 | Passed |
| Rust capnp-rpc 0.28.1 | 7/8 | Untested | Untested | Timed out |
| Rust capnp-rpc 0.28.2 (pinned) | 8/8 | 12/12 | 15/15 | Passed |

On Rust 0.28.1, the gate opened and C++ forwarded the early calls back to Rust with `sendResultsTo.yourself`. C++ then redirected the results with `takeFromOtherQuestion`. Rust left the completion future unpolled, so the caller waited until the deadline. The same workload also timed out against an ordinary C++ server with the gate removed and completed against an ordinary Rust server.

Rust 0.28.2 drives the redirected call to completion and sends `resultsSentElsewhere` when the result is claimed or discarded. The existing case passes with the released crate. [Rust release changelog](https://github.com/capnproto/capnproto-rust/blob/capnp-rpc-v0.28.2/capnp-rpc/CHANGELOG.md)

## Open coverage

| Protocol area | Candidate observation |
| --- | --- |
| Callbacks and cap tables | Retain a callback across separate calls and verify independent lifetimes when one of several aliases is released. |
| Promises and Resolve | Calls queued across a promise resolving to another promise reach the final object once and in order. A rejection reaches every dependent call. |
| Embargo and path shortening | Exercise promise rejection during path shortening and independent traffic on an unrelated capability. |
| Finish, Release, and lifetime | Exercise Finish crossing an outstanding Return and the implicit release of result capabilities. |
| Tail calls | Results redirected to another question satisfy the original caller, including calls pipelined on its results. |
| Shutdown | Disconnect during a callback. Verify a second live connection continues to work. |
| Streaming | A later non-streaming read observes the effects of preceding streaming writes. |
| Persistence and multi-vat profiles | Restore a saved capability across connections. Exercise three-party handoff with each vat under test and check delivery across the handoff. Define the transport profile for each case. |

When adding a historical case, record the upstream issue or commit, the externally observable rule, the affected role, and the versions actually tested. Define gates at message or application events so the schedule can be replayed. Keep optional optimizations and profile-specific behavior explicit in the case definition.
