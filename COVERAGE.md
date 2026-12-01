# RPC coverage ledger

## Executable in version 0.1

| Case | Adapter role | Rule and observable |
| --- | --- | --- |
| caller-chain | Caller | An unanswered branch may be targeted through the child field of its promised answer. Two such hops and their final read must reach the peer while both branch results are held. The client checks the returned value 47. |
| callee-chain | Callee | Deliver a dependent call through two promised child fields. The leaf with path 4,7 returns 47. |
| callee-siblings | Callee | Resolve independent children of a shared promised parent to their respective objects. Reads of two siblings and their parent yield 82, 83, and 8. |
| callee-null | Callee | A call pipelined on a null result fails. After observing that failure, the caller can still use the root on the same connection. |

The normative wire definitions for these cases are Bootstrap, Call.target, PromisedAnswer.transform, Return.results, and Payload. [Protocol schema](https://github.com/capnproto/capnproto/blob/5f160ba386e6de2d72f98b0c8f3f3197653b04a9/c%2B%2B/src/capnp/rpc.capnp)

## Regression provenance

| Upstream evidence | Connection to this suite | Verification status |
| --- | --- | --- |
| [Go chained pipeline fix #605](https://github.com/capnproto/go-capnp/pull/605) | Motivates the two-hop and sibling cases. These probe routing through multiple unresolved results. | Related coverage. Checking the upstream regression against affected and fixed Go versions is open. |
| [Rust pipelining on null, v0.7.1](https://github.com/capnproto/capnproto-rust/blob/master/capnp-rpc/CHANGELOG.md) | Motivates callee-null. Its oracle uses call failure and continued connection usability. | Runs against modern C++ and Rust. Historical version comparison is open. |

## Open coverage

| Protocol area | Candidate observation |
| --- | --- |
| Bootstrap and ordinary calls | Several simultaneous questions receive their own results even when answered in reverse order. An unknown method leaves other calls usable. |
| Callbacks and cap tables | A capability received in a parameter can be called while the outer call is outstanding. Passing the same capability twice preserves both usable references. |
| Promises and Resolve | Calls queued across a promise resolving to another promise reach the final object once and in order. A rejection reaches every dependent call. |
| Embargo and path shortening | Calls through an echoed local capability retain delivery order across the transition from remote proxy to local dispatch. |
| Finish, Release, and lifetime | Finishing one question or releasing one alias leaves independently retained references callable. Exercise both legal orderings of Finish crossing Return. |
| Tail calls | Results redirected to another question satisfy the original caller, including calls pipelined on its results. |
| Shutdown | Outstanding calls and callbacks settle on disconnect. Unrelated connections continue to work. |
| Streaming | A later non-streaming read observes the effects of preceding streaming writes. |
| Persistence and multi-vat profiles | Restore a saved capability across connections. Exercise three-party handoff with each vat under test and check delivery across the handoff. Define the transport profile for each case. |

When adding a historical case, record the upstream issue or commit, the externally observable rule, the affected role, and the versions actually tested. Define gates at message or application events so the schedule can be replayed. Keep optional optimizations and profile-specific behavior explicit in the case definition.
