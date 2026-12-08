# RPC coverage ledger

## Executable in version 0.10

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
| caller-resolve-fulfill / callee-resolve-fulfill | Caller / callee | A promise resolves to another promise and then a counter Node. Calls through the original reference yield 40, 41, and 42. A direct call to the destination yields 43. |
| caller-resolve-reject / callee-resolve-reject | Caller / callee | A second promise breaks. Reads issued before, between, and after the two resolutions all fail. The independent destination and root remain usable. |
| callee-resolve-pipeline-chain | Callee | Pipeline a branch, a second branch, and a leaf read on an exported promise before resolving it. The leaf read must return 4047. |
| callee-stream-order | Callee | Hold the first streaming write open with a callback. An ordinary total issued behind three writes must observe all of them and return 7. |
| callee-finish-parent | Callee | Finish an unresolved branch while its pipelined read is outstanding. Fulfilling the parent promise must deliver the read to child 404. |
| caller-finish-crossing | Caller | Hold a capability-bearing Return across application discard. The independent root still advances, and Finish or Release retires the discarded export exactly once. |
| caller-redirected-result | Caller | Explicitly tail-call a callback after observing a pipelined next. Check the matching redirected return and acknowledgement. Calls through the pipeline, actual result, and original root advance the same counter. |
| caller-tribble-receiver-hosted | Caller | Reflect the caller’s locally fulfilled promise back as `receiverHosted`. Two calls on the same echo pipeline straddle its Return and must receive 0 and 1 in order. A direct root call then receives 2. |
| caller-tribble-resolve | Caller | Send two calls on the same imported promise across an explicit Resolve to a reflected caller export. They must receive 40 and 41 in issue order, followed by 42 on the destination. |
| caller-abort | Caller | The peer sends Abort with three reads outstanding and closes. All three fail, and a later read on the root also fails. |
| caller-no-finish | Caller | Every Return sets `noFinishNeeded`. Calls in later batches still receive their own values whether or not the caller sends Finish. |
| caller-exception-types | Caller | Five reads fail with each defined exception type and one undefined type. Interleaved and later counter calls succeed on the same connection. |
| caller-callback-aliases | Caller | Two invoke calls carry the same local Node. One Return releases its parameter reference with `releaseParamCaps`. The other reference still reaches the Node in a later call and observes counter 42. |
| callee-unknown-interface | Callee | A call on an unknown interface ID returns `unimplemented`. A concurrent and a later counter call succeed. |
| callee-unimplemented-message | Callee | A Join message and a message with an undefined type are each echoed in `unimplemented`. The root then answers a call. |
| callee-cap-descriptors | Callee | Parameters described as `receiverAnswer` and `receiverHosted` reach the adapter’s own child and root. A `none` descriptor is a null capability whose call fails. |
| callee-call-encoding | Callee | Calls pipelined on an unreturned bootstrap, `noop` transform steps, messages in one-word segments, a target answer that has returned, and the `noPromisePipelining` hint all reach the intended Node. |
| callee-concurrent-calls | Callee | 256 outstanding calls with sparse descending question IDs each return their position in send order. |
| callee-release-params | Callee | Two calls carry the same peer-hosted callback. The adapter gives back exactly two references after the calls complete and none afterwards. |
| callee-cancel-callback | Callee | Finish arrives while the call waits on a callback. The root keeps serving, the canceled call gets exactly one Return, and the callback question and reference are retired once. |
| callee-disconnect-callback | Callee | The peer disconnects while the adapter waits on a callback. The server exits successfully. |
| callee-disembargo | Callee | Calls pipelined on an echo of the peer’s own capability are forwarded back in order. The Disembargo loopback follows them and targets the reflected export. |
| callee-resolve-export | Callee | An exported promise is followed by Resolve. The reference in Resolve outlives Release of the promise and of the destination’s earlier reference. |
| callee-release-promise | Callee | Release of an exported promise crosses its Resolve. The destination and root remain usable. |
| callee-redirected-result | Callee | A call with `sendResultsTo.yourself` returns `resultsSentElsewhere`, and the callback answered with `takeFromOtherQuestion` yields its value. |
| callee-redirect-exception | Callee | A redirected call fails. The callback that takes its outcome fails, and the root keeps serving. |
| proxy-disembargo | Proxy | A capability travels through the proxy to a second vat and back. The caller’s Disembargo reaches the proxy while the proxy awaits its own from the second vat. The proxy keeps the connection open, delivers both pipelined calls in order as 40 and 41, and then reflects the Disembargo. |
| proxy-disembargo-promise | Proxy | The same exchange with a callback that the caller exports as a promise and never resolves. The proxy reflects the Disembargo once its own embargo lifts and does not wait for the promise to settle. |
| proxy-disembargo-finish | Proxy | The first exchange, with Finish for the echo sent directly after the caller’s Disembargo. The calls and the Disembargo addressed to the echo result outlive its answer. Both calls still arrive in order as 40 and 41 ahead of the reflected Disembargo. |

The normative wire definitions for these cases include Bootstrap, Call.target, Call.sendResultsTo, PromisedAnswer.transform, Return, Finish, Release, Abort, Unimplemented, Exception.Type, Resolve, Payload, CapDescriptor and the delivery-order rule in Disembargo. [Protocol schema](https://github.com/capnproto/capnproto/blob/5f160ba386e6de2d72f98b0c8f3f3197653b04a9/c%2B%2B/src/capnp/rpc.capnp)

## Regression provenance

| Upstream evidence | Connection to this suite | Verification status |
| --- | --- | --- |
| [Go chained pipeline fix #605](https://github.com/capnproto/go-capnp/pull/605) | The original caller-chain and callee-chain pass on both revisions. The queued branches in callee-resolve-pipeline-chain distinguish them. | Verified failure on `3adab7c24d17` and pass on `5f984c42aa2e` (v3.1.0-alpha.1). |
| [Rust pipelining on null, v0.7.1](https://github.com/capnproto/capnproto-rust/blob/master/capnp-rpc/CHANGELOG.md) | Motivates callee-null. Its oracle uses call failure and continued connection usability. | Runs against modern C++ and Rust. Historical version comparison is open. |
| [Rust embargo ordering test](https://github.com/capnproto/capnproto-rust/blob/capnp-rpc-v0.28.1/capnp-rpc/test/test.rs#L848) | Motivates using a sequence counter through an echoed local capability before and after the echo returns. | The gated case catches a deliberately premature switch to the original local reference. |
| [Rust redirected-call fix](https://github.com/capnproto/capnproto-rust/commit/284df7a0ce27932598d8dc6a8b0e15a6c2c7bcf1) | `caller-loopback-order` exercises C++ forwarding a pipelined call back to the Rust caller. | Verified against C++ 1.1.0 with the published Rust crates. The case timed out on 0.28.1 and passed on 0.28.2. |
| [Rust exported promise chain, 0.20.1](https://github.com/capnproto/capnproto-rust/blob/capnp-rpc-v0.28.2/capnp-rpc/CHANGELOG.md) | The callee promise cases resolve an exported promise to another promise. | Verified on the current adapters. The historical Rust version pair is untested. |
| [Rust streaming ordering, 0.25.1](https://github.com/capnproto/capnproto-rust/blob/capnp-rpc-v0.28.2/capnp-rpc/CHANGELOG.md) | callee-stream-order checks the total while the first write is delayed. | The same adapter source returned 6 on 0.25.0 and the expected 7 on 0.25.1. |
| [Rust release-on-cancel test sketch](https://github.com/capnproto/capnproto-rust/blob/capnp-rpc-v0.28.2/capnp-rpc/test/test.rs#L567) | caller-finish-crossing places the discard between two wire events and tracks the discarded result reference. | C++, Rust, and Go sent Finish before delivery of the held Return in observed runs. A separate caller that deferred retirement until delivery also passed. |
| [C++ reflected-hosted Tribble case](https://github.com/capnproto/capnproto/blob/9a886f9fe8c7d0d3055911003ee73d87169035ef/c%2B%2B/src/capnp/rpc-test.c%2B%2B#L1494) | caller-tribble-receiver-hosted uses the upstream two-party schedule and observes delivery order on the destination counter. | C++ passes at both `0368024276bb` and `9a886f9fe8c7`. Go v3.1.0-alpha.2 and a caller that deliberately switches early both reverse the first two calls. |
| [Rust multi-hop Disembargo issue #529](https://github.com/capnproto/capnproto-rust/issues/529), after [C++ fix #1656](https://github.com/capnproto/capnproto/pull/1656) | proxy-disembargo and proxy-disembargo-promise follow the two upstream two-hop embargo tests, with the wire peer at both ends holding the second vat’s Disembargo reflection. | C++ 1.1.0 and Rust 0.28.3 and 0.28.4 pass both. Rust 0.28.2 aborts the front connection in both. No tested version waits for the unresolved promise, so the second case has not been seen to fail on its own. |
| Rust test `finish_preserves_pending_loopback` in `capnp-rpc/test/redirect_test.rs` | proxy-disembargo-finish retires the echo answer while the proxy’s `set_pipeline()` capability is still unresolved. The proxy overwrites that capability in its results, so after Finish nothing but the pending calls and the pending Disembargo refers to it. | C++ 1.1.0 passes. Rust capnp-rpc 0.28.4 passes with capnp 0.28.4 and aborts the front connection with capnp 0.28.6, which releases an overwritten result capability. That pair passes the other 45 cases. Rust capnp-rpc 0.28.5 keeps the early pipeline capability alive and passes with capnp 0.28.6. |
| [Rust Tribble ordering issue #575](https://github.com/capnproto/capnproto-rust/issues/575) | caller-tribble-resolve exercises a reflected export during explicit resolution of an imported promise. | C++ 1.1.0 and Rust 0.28.3 preserve order. Rust 0.28.2 and Go v3.1.0-alpha.2 deliver the later call first. |

## Observed interoperability results

| Adapter tested against the C++ 1.1.0 peer | Suite 0.2 | Suite 0.3 | Suite 0.4 | Suite 0.5 | Suite 0.6 | Suite 0.7 | Suite 0.8 | Suite 0.9 | Suite 0.10 | `caller-loopback-order` |
| --- | --- | --- | --- | --- | --- | --- | --- | --- | --- | --- |
| C++ 1.1.0 | 8/8 | 12/12 | 15/15 | 21/21 | 24/24 | 26/26 | 43/43 | 45/45 | 46/46 | Passed |
| Rust capnp-rpc 0.28.1 | 7/8 | Untested | Untested | Untested | 22/24 | Untested | Untested | Untested | Untested | Timed out |
| Rust capnp-rpc 0.28.2 | 8/8 | 12/12 | 15/15 | 21/21 | 24/24 | 25/26 | Untested | 41/45 | Untested | Passed |
| Rust capnp-rpc 0.28.3 | Untested | Untested | Untested | Untested | Untested | 26/26 | 42/43 | 44/45 | Untested | Passed |
| Rust capnp-rpc 0.28.4 with capnp 0.28.4 | Untested | Untested | Untested | Untested | Untested | Untested | 43/43 | 45/45 | 46/46 | Passed |
| Rust capnp-rpc 0.28.4 with capnp 0.28.6 | Untested | Untested | Untested | Untested | Untested | Untested | Untested | Untested | 45/46 | Passed |
| Rust capnp-rpc 0.28.5 with capnp 0.28.6 (pinned) | Untested | Untested | Untested | Untested | Untested | Untested | Untested | Untested | 46/46 | Passed |
| Go v3.1.0-alpha.2 (pinned) | Untested | Untested | Untested | 20/21 | 22/24 | 22/26 | 37/43 | Untested | Untested | Failed |

Go v3.1.0-alpha.2 reports an unhandled `takeFromOtherQuestion` return from the C++ peer in both caller-loopback-order and caller-redirected-result. The standalone case times out on Rust 0.28.1 and passes on 0.28.2.

In caller-tribble-receiver-hosted, Go v3.1.0-alpha.2 sends a later next directly to the root before the peer releases the early callback. The earlier call receives 1. The peer uses ordinary callback calls and returns for this observation.

Rust 0.28.2 keeps both calls on the original echo pipeline in caller-tribble-receiver-hosted. In caller-tribble-resolve, its later call reaches the destination directly while the early call is held. It receives 40, leaving 41 for the early call. Go shows the same reversal. Rust 0.28.3 preserves the order and passes the case in 20 repeated runs.

On Rust 0.28.1, the gate opened and C++ forwarded the early calls back to Rust with `sendResultsTo.yourself`. C++ then redirected the results with `takeFromOtherQuestion`. Rust left the completion future unpolled, so the caller waited until the deadline. The same workload also timed out against an ordinary C++ server with the gate removed and completed against an ordinary Rust server.

Rust 0.28.2 drives the redirected call to completion and sends `resultsSentElsewhere` when the result is claimed or discarded. The existing case passes with the released crate. [Rust release changelog](https://github.com/capnproto/capnproto-rust/blob/capnp-rpc-v0.28.2/capnp-rpc/CHANGELOG.md)

In callee-cancel-callback, Rust 0.28.3 cancels the invoke when Finish arrives. It sends Finish for its callback question and Release for the callback, and never sends a Return for the invoke. The Finish definition allows a `canceled` Return or a normal Return after completion. A C++ caller keeps a finished question in its table until the Return arrives, so the missing Return leaves that question ID reserved for the life of the connection. C++ 1.1.0 sends `canceled` once the callback returns. Go v3.1.0-alpha.2 sends an exception Return after canceling its callback question. Rust 0.28.4 sends the Return and passes the case in 20 repeated runs.

In proxy-disembargo and proxy-disembargo-promise, Rust 0.28.2 answers the caller’s Disembargo with Abort, reporting "'Disembargo' of type 'senderLoopback' sent to an object that does not point back to the sender." The target is the echo answer’s pipeline, which at that moment is a promise held by the proxy’s own embargo on the back connection. Rust 0.28.3 waits until that promise reaches the capability named in the Return and then reflects, including when that capability is an unresolved import promise. Rust 0.28.4 and C++ 1.1.0 pass 30 repeated runs of each case. On suite 0.9, Rust 0.28.2 also fails caller-tribble-resolve and callee-cancel-callback, and 0.28.3 fails callee-cancel-callback.

Rust’s built-in forwarding of a call on an imported capability copies the results after the forwarded call returns, so a pass-through proxy queues pipelined calls and never enters the embargoed state. The Rust adapter’s proxy therefore forwards echo in application code and calls `set_pipeline()` on the forwarded call’s pipeline. The C++ adapter serves the back bootstrap directly, and C++ forwards it as a tail call.

In proxy-disembargo-finish, the Rust proxy’s results first hold the forwarded call’s pipeline capability and then the capability from the back’s Return. capnp 0.28.4 keeps the overwritten capability in the results’ capability table until the message is dropped, and with capnp-rpc 0.28.4 that reference alone keeps the pipeline capability alive after Finish. capnp 0.28.6 releases a capability when its pointer is overwritten. Paired with capnp-rpc 0.28.4, it drops the pipeline capability at Finish and answers the pending Disembargo with Abort, reporting "'Disembargo' of type 'senderLoopback' sent to an object that does not point back to the sender." capnp-rpc 0.28.5 has the waiting pipeline hold the early capability itself and passes with capnp 0.28.6. C++ 1.1.0, Rust capnp-rpc 0.28.4 with capnp 0.28.4, and Rust capnp-rpc 0.28.5 with capnp 0.28.6 pass 30 repeated runs of the case.

In callee-redirected-result and callee-redirect-exception, Go v3.1.0-alpha.2 answers the peer’s Call with `sendResultsTo.yourself` with `unimplemented`. This is the callee-side counterpart of its failures in caller-loopback-order and caller-redirected-result.

C++ 1.1.0 fails a call whose target is the bootstrap answer with a `noop` transform step, reporting "Invalid pipeline transform". It accepts the same step on the answer to an ordinary call. callee-call-encoding uses `noop` only on ordinary answers so that the reference adapter passes. The bootstrap variant has no case.

The Go results use an adapter binary built on 2026-12-01 from the current sources. No Go toolchain was available when the 0.8, 0.9, and 0.10 cases were added. The Go adapter’s proxy mode is written and has not been compiled.

## Open coverage

| Protocol area | Candidate observation |
| --- | --- |
| Promises and Resolve | In the caller role, drop the last reference to an imported promise while its Resolve is in flight. Resolve an exported promise to a capability the peer hosts and check the Disembargo the adapter sends. |
| Embargo and path shortening | Exercise promise rejection during path shortening and independent traffic on an unrelated capability. |
| Finish, Release, and lifetime | Finish with `releaseResultCaps` and check that the result exports are gone. Cancel a call that has pipelined dependents. |
| Tail calls | Pipeline calls on a redirected result that fails. Finish a redirected call before its result is claimed. |
| Shutdown | Send Abort to a serving adapter and define its exit status. Verify a second live connection continues to work. |
| Protocol errors | Send a duplicate question ID, a Return for an unknown question, and a call on an unknown export. Define whether the adapter aborts or answers. |
| Message encoding | Use `noop` in a transform on the bootstrap answer. Send packed-size limits, deep transforms, and large payloads. |
| Streaming | Propagate a streaming call failure to a subsequent call on the same capability. |
| Persistence and multi-vat profiles | Restore a saved capability across connections. Exercise three-party handoff with each vat under test and check delivery across the handoff. Define the transport profile for each case. |

When adding a historical case, record the upstream issue or commit, the externally observable rule, the affected role, and the versions actually tested. Define gates at message or application events so the schedule can be replayed. Keep optional optimizations and profile-specific behavior explicit in the case definition.
