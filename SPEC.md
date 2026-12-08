# Adapter contract, version 0.10

## Process and transport

The runner starts a new adapter process per case. File descriptors 0 and 1 refer to the same connected, full-duplex Unix stream socket. Read from stdin and write to stdout using ordinary unpacked Cap’n Proto stream framing and the two-party RPC protocol. An adapter may wrap fd 0 as a duplex socket. Stderr is available for diagnostics.

* `ADAPTER server` takes the two-party server side and exports a fresh root Node as bootstrap. Repeated bootstrap requests on that connection return references to the same root. Serve until peer disconnect, then exit successfully.
* `ADAPTER proxy` has a second connected Unix stream socket, the back connection, as file descriptor 3. Take the client side there and obtain its bootstrap capability. Take the server side on fd 0 and export a bootstrap capability on which every `read` and `echo` call goes on to the back bootstrap and returns its result. The RPC system’s own forwarding of an imported capability is sufficient. A call pipelined on the result of a forwarded echo should go on to the back without waiting for that echo to return, where the implementation offers a way to do so, such as a tail call or an early pipeline. Serve until the peer disconnects fd 0, then exit successfully.
* `ADAPTER client CASE_PATH` takes the two-party client side, bootstraps a Node, interprets the named UTF-8 case file, checks every result, and exits. Exit zero on success and nonzero on an unexpected value, exception, or transport failure.

The harness records success only after both processes exit successfully. A timeout reports the last available diagnostics. Each test gets its own process pair so that one failed connection cannot affect subsequent cases.

## Application behavior

Each Node carries an immutable UInt32 value and a mutable UInt32 counter initialized to that value. The bootstrap Node has value zero. Its methods are defined in [conformance.capnp](schema/conformance.capnp).

* `branch(digit)` returns a child Node whose value is `(10 * parentValue + digit) mod 2^32`. For digit 255 the call succeeds and the child field is null.
* `read()` returns the receiving Node’s immutable value.
* `next()` returns the current counter and increments it modulo 2^32 when the call is delivered.
* `echo(node)` returns the capability passed to it.
* `invoke(node)` issues one `next()` on the argument at delivery of the outer call, then returns its result or propagates its failure.
* `begin()` creates a pending Node capability and a concrete destination Node initialized to 40. Return both immediately. The receiver keeps the resolver and destination. Only one resolution sequence is active on a Node at a time.
* `advance(chain)` resolves the current promise to a fresh pending Node promise and retains its resolver. `advance(fulfill)` resolves the current promise to the destination. `advance(reject)` breaks the current promise with a call failure. Either terminal step ends the sequence.
* Each Node has a separate UInt32 sum initialized to zero. The streaming method `write(amount, gate)` first awaits a read on the gate if present, then adds the amount modulo 2^32. The ordinary method `total()` returns the sum.

## Case instructions

The first word of the header names the adapter role, `caller`, `callee`, or `proxy`. A second word selects a peer schedule. A proxy file consists of the header alone. Caller adapters interpret the instructions the same way for all schedules. Each subsequent line is one instruction with decimal unsigned integer operands or a named resolution stage. Slot 0 holds the bootstrap capability.

| Instruction | Action |
| --- | --- |
| `branch SLOT DIGIT` | Issue the call on SLOT. Append its promised child to the slot table immediately. DIGIT fits in eight bits. |
| `read SLOT EXPECTED` | Issue a read on SLOT and expect the given UInt32 value. |
| `reject SLOT` | Issue a read on SLOT and expect a call failure. Exception text is implementation-specific. |
| `unknown SLOT` | The peer calls Node method ordinal 65535 on SLOT and expects an exception of type `unimplemented`. Used only with the plain `callee` header. |
| `unknown-child SLOT` | Like `unknown`, with a caller that expects a Node in pointer field 0 of the result. Append the promised Node immediately so later calls can target it while the parent is pending. Used only with the plain `callee` header. |
| `local VALUE` | Append a fresh caller-hosted Node with this initial value. |
| `echo SLOT ARG` | Call echo on SLOT with the capability in ARG. Append the promised Node to the slot table immediately. |
| `reflect-echo SLOT` | Create a fresh unresolved local Node promise and send it to SLOT in an echo call. Issue and await a root read, checking for zero. Fulfill the local promise with SLOT and append the original echo pipeline to the slot table. Leave echo outstanding. |
| `discard-echo SLOT ARG` | Send echo on SLOT with ARG. While holding its pending answer, issue and await a root read and check that it returns zero. Discard the echo answer and pipeline, requesting cancellation if the API supports it. Continue without waiting for the echo result. |
| `echo-next SLOT ARG EXPECTED` | Send echo on SLOT with ARG. Immediately issue next through its promised Node. Obtain the Node from the actual echo response and check the pipelined next against EXPECTED. Then issue next on the returned Node and check EXPECTED + 1 modulo 2^32. |
| `next SLOT EXPECTED` | Call next on SLOT and check its returned counter. |
| `invoke SLOT ARG EXPECTED` | Call invoke on SLOT with the capability in ARG. Check the returned callback value. |
| `await SLOT` | Wait for the branch or echo that created SLOT to return successfully. Keep using the original pipeline reference. Other outstanding calls can still be pending. For a local, bootstrap, or previously awaited slot, continue immediately. |
| `begin SLOT` | Wait for begin on SLOT to return. Append the pending capability and the independent destination from the response as two consecutive slots. Keep the original pending reference throughout the case. |
| `advance SLOT STAGE` | Issue advance on SLOT and wait for its acknowledgement. STAGE is `chain`, `fulfill`, or `reject`. Earlier calls in the batch may still be outstanding. |
| `stream-batch SLOT` | Callee cases only. On a fresh Node in SLOT send streaming writes of 1, 2, and 4, with a caller-hosted read gate on the first write. Issue total before opening the gate. After the callback arrives, open the gate, check that total returns 7, and check write completion. |
| `sync` | Check all outstanding call outcomes, including branch and echo completion. Keep the slots for subsequent instructions. |

Issue calls in script order through the implementation’s public RPC API. A batch ends at `sync` or end of file. Within a batch, issue each call immediately. The explicit barriers are `await`, `begin`, `advance`, `reflect-echo`, `discard-echo`, `echo-next`, and the callee-only `stream-batch` workload. End of file implies a final sync.

## Wire observations

For plain `callee` cases, the C++ peer drives the script as a normal client and checks the outcomes. For `caller-chain`, the scripted peer answers bootstrap immediately, then holds every branch result until the terminal read arrives. It checks the method, digit, preceding question ID, and child pointer-field transform at each hop. It accepts either a direct call on the bootstrap export or a call pipelined on bootstrap, ignores no-op transforms, and uses question IDs chosen by the adapter. It then returns the actual values and waits for the adapter to finish its checks.

The plain `caller` header supports a single positive chain followed by one read. Plain `callee` files accept all instructions. A callee file that names a wire schedule defined below can consist of the header alone. The peer then follows that fixed schedule against the adapter’s ordinary server.

For `caller loopback`, the peer runs an ordinary C++ RPC server behind a gate on its incoming stream. It buffers echo until it observes a next targeting the echo’s promised answer, then delivers only echo. The client can receive the answer identifying its own Node while earlier next calls are still in transit. The script waits for echo, issues more next calls on the same slot, and issues an independent root read as a marker. Receipt of that read opens the gate and delivers all held messages in arrival order. The reported counter values reveal any overtaking. The client may keep proxying calls or shorten the path to its local Node. The callee variant uses a normal client with the same application workload. New wire assertions should identify which event opens a gate and which legal alternatives the assertion accepts. Every transport direction preserves message order.

For `caller reverse`, the peer accepts root `next`, `read`, and `reject` instructions. It waits for every call in a batch, computes counter values in call delivery order, then sends the replies in reverse order using the caller’s question IDs. A `reject` instruction makes that particular read return a `failed` exception. A later batch uses the same connection and counter.

For `callee reuse`, each batch contains a root branch and a read on its promised child. The peer keeps bootstrap question 0 open, assigns question 1 to the branch and question 2 to the read, and sends both calls before waiting. It accepts the two returns in either order, checks the child and its value, and sends Finish for both questions before reusing their IDs in the next batch.

For `caller disconnect`, the peer answers a root read successfully. After the first sync it holds every read in the next batch. Receipt of the last read closes the socket with all those questions outstanding. The caller must observe a failure for each one, sync, and observe another failure on the same root after disconnect. The peer sends no individual exceptions.

For `callee release`, the peer obtains three bootstrap references. It finishes each question with `releaseResultCaps = false` and calls `next` on the first reference. It then releases the first two references. When they share an export ID it sends one `Release` with count two. Otherwise it releases each ID separately. The second `next` uses the third reference and must observe the increment made by the first call.

For `caller resolve`, begin returns P as a `senderPromise` and D as a `senderHosted` capability. The peer sends a Resolve from P to a second promise Q before acknowledging the first advance. Before acknowledging the terminal advance, it sends another Resolve from Q to D or an exception. Requests routed through pending promises are held until that terminal step. The peer also accepts calls forwarded through earlier references. A final root read marks the end, after the caller has checked all results and the counter on D. The corresponding callee cases exercise the exporter through its public API and check application outcomes.

For `callee finish-parent`, the peer targets the pending Node from begin with a branch and pipelines a read through the branch’s child. It sends Finish for the branch before advancing the root to fulfill the promise. The peer accepts canceled or successful completion of the discarded branch and checks the live read independently. The adapter may return the three outstanding answers in any order.

For `caller finish-crossing`, the peer prepares the echo Return with a fresh export ID for the same root. Acknowledging the first root read lets the caller discard the question. A second root read allows asynchronous cancellation to run while the Return is held. The peer delivers the Return when it receives the echo Finish, or when the retained root receives its next call if the runtime defers Finish. The caller must observe the original root counter advance. The final read completes when the peer has received Finish and accounted for the discarded export exactly once via `releaseResultCaps` or a separate Release. The peer checks for duplicate releases through teardown.

For `caller redirect`, an invoke registers a caller-hosted callback and advances its counter from 40 to 41. The peer holds a subsequent echo(root) until it sees a next pipelined on the echo result. It then releases both calls and tail-calls the callback’s echo(root). The gate verifies that the outbound call has `sendResultsTo.yourself`, the original echo Return claims that question with `takeFromOtherQuestion`, and the adapter returns `resultsSentElsewhere` for it. The pipelined next, the next through the actual returned Node, and a direct root next must yield 0, 1, and 2 respectively. This schedule allows the acknowledgement to arrive on either side of the claim.

For `caller tribble`, the setup read confirms that the peer holds the caller’s unresolved echo argument. The caller fulfills it with the peer’s root and issues an early next through the echo pipeline. The peer waits for that call and, for a `senderPromise`, its Resolve to the root. A `senderHosted` forwarding proxy can proceed without Resolve. The peer answers echo with `receiverHosted` naming the caller’s original export, and forwards the early next through that export. It holds the forwarded call and subsequent outbound traffic in order. After awaiting echo, the caller issues a second next on the same pipeline and a root read. Receipt of this independent read opens the gate, even if the caller has queued the second next locally. The peer forwards further calls to the old pipeline along the original route and answers loopback Disembargo requests on that route. The two pipeline calls must receive 0 and 1 in issue order, and a direct root next after sync must receive 2.

For `caller tribble-resolve`, begin returns a peer-hosted promise Q and a destination D with counter 40. The caller obtains Q from the completed response. It uses reflect-echo on D to export its own promise P and fulfill P with D. It sends next on Q, then advances the root. Once the peer has the early next, the advance, and the caller’s resolution (if P was exported as a promise), it returns the echo and sends an explicit Resolve for Q naming the original caller export P as `receiverHosted`. Resolve precedes the advance acknowledgement on the same stream. The caller then sends another next on the same Q and a root read. As in the echo case, the root read releases the early forwarded call and all following traffic in order. Both continuing to forward through Q and shortening the route after preserving order are valid. The early and late calls must receive 40 and 41 respectively. After sync, a direct next on D must receive 42.

For `caller abort`, the schedule matches `caller disconnect`, and the peer sends an Abort message before closing the socket.

For `caller no-finish`, the peer follows the `caller reverse` schedule and sets `noFinishNeeded` on every Return. The caller may send Finish or omit it. Later batches on the same connection must still receive their own values.

For `caller exception-types`, the peer follows the `caller reverse` schedule. Successive `reject` instructions receive exceptions of type `failed`, `overloaded`, `disconnected`, `unimplemented`, and the undefined value 77. Each is a failure of that call alone. The connection stays usable.

For `caller callback-aliases`, two outstanding invoke calls carry the same caller-hosted Node. The peer calls next on each parameter reference and expects 40 and 41. It answers the first invoke with `releaseParamCaps = true` and the second with `releaseParamCaps = false`. On the following root read it calls next through the second reference and expects 42 before answering. On the final root read it sends Release for that reference. The two descriptors can share an export ID or use separate ones.

The remaining schedules drive an adapter server at the wire level. The peer bootstraps with question 0 and addresses the root by its export ID unless stated otherwise. Where a schedule uses a callback, the peer exports its own Node as `senderHosted` ID 7 with counter 40. The peer ignores Resolve messages it does not need. After the last check it finishes its questions, closes its write side, and reads until the adapter disconnects.

For `callee unknown-interface`, a call with an unassigned interface ID is sent together with a root next. The first must return an `unimplemented` exception. The second and a later next return 0 and 1.

For `callee unimplemented-message`, the peer sends a Join message and then a message whose union discriminant is 200. The adapter must answer each with `unimplemented` echoing the message, and a root next must then return 0.

For `callee cap-descriptors`, the peer passes capabilities the adapter hosts. An echo names the child of a returned branch as `receiverAnswer`, and a read pipelined on the echo returns the child’s value 4. An invoke names the root as `receiverHosted` and returns the root counter 0. An invoke whose descriptor is `none` fails. Root next calls after each step return 1 and 2.

For `callee encoding`, the peer sends Bootstrap, a branch pipelined on the bootstrap answer, and a read pipelined on the branch, all before reading. The read’s transform surrounds the child field with `noop` steps. A second branch and read use messages split into one-word segments. A third read targets the second branch’s answer after its Return and before its Finish. A final next sets `noPromisePipelining`. The reads return 4, 7, and 7 and the next returns 0.

For `callee concurrent-calls`, the peer sends 256 root next calls with question IDs descending from 5000 in steps of three, then collects the answers in reverse. Each call must return its position in send order. After Finish for all of them a further next returns 256.

For `callee release-params`, two invoke calls each carry the callback. The adapter’s two next calls on it receive 40 and 41, and the invokes return those values in issue order. Each descriptor grants one reference. The adapter gives each back either with `releaseParamCaps` on the invoke’s Return or with Release. The peer waits until both are returned, then checks a root read. It fails on any further Release and on a callback call made after the last reference is gone.

For `callee cancel-callback`, the peer sends invoke with the callback, waits for the adapter’s next on it, and sends Finish for the invoke. A root next must return 0 while the callback is outstanding. The peer then answers the callback with 40 and checks that another root next returns 1. Before shutdown the adapter must send exactly one Return for the invoke, either `canceled`, an exception, or the result 40. It must also send Finish for its callback question and give back its callback reference exactly once.

For `callee disconnect-callback`, the peer sends invoke with the callback, waits for the adapter’s next on it, and closes the socket. The adapter must exit successfully.

For `callee disembargo`, the peer sends echo with the callback and two next calls pipelined on the echo result. The adapter forwards those calls to the callback, where they receive 40 and 41. The adapter may answer them directly or with `takeFromOtherQuestion` naming a forwarded call that had `sendResultsTo.yourself`. If the echo Return names the callback as `receiverHosted`, the peer sends Disembargo with `senderLoopback` targeting the echo’s promised result. The adapter must reply with `receiverLoopback` carrying the same ID and targeting export 7, after both forwarded calls. An adapter that returns a proxy receives no Disembargo.

For `callee resolve-export`, the peer calls begin, finishes it with `releaseResultCaps = false`, sends next on the pending export, and advances the root to fulfill. If the pending Node was a `senderPromise`, the adapter must send Resolve naming a hosted capability. The peer releases the promise and the destination reference from begin. The queued next returns 40, and a next on the reference that Resolve carried returns 41. If the pending Node was `senderHosted`, the peer uses it as that reference.

For `callee release-promise`, the peer sends the fulfilling advance followed at once by Release of the pending export. The Release crosses any Resolve the adapter sends. The peer releases the capability in such a Resolve. Two next calls on the destination return 40 and 41 and a root read returns 0.

For `callee redirect`, the peer sends invoke with the callback and waits for the adapter’s next on it. It then sends a root next with `sendResultsTo.yourself` and answers the callback with `takeFromOtherQuestion` naming that call. The invoke must return the root counter 0, the redirected call must return `resultsSentElsewhere`, and a later root next returns 1. For `callee redirect-exception`, the redirected call names method ordinal 65535. The invoke must fail. The redirected call returns `resultsSentElsewhere` or the exception, and a later root next returns 0.

For `proxy disembargo`, the peer is the client Alice on the front connection and the server Carol on the back. Alice sends echo with her callback, a next pipelined on the echo result, and a root read. Carol answers root reads at once. When the read returns, Carol answers the forwarded echo with `receiverHosted` naming the proxy’s own export of the callback and keeps `releaseParamCaps` false. She holds any next that the proxy pipelined on the forwarded echo. A proxy that queues the pipelined call until echo returns is also accepted, and Carol then holds nothing. If the echo Return on the front names the callback as `receiverHosted`, Alice sends a second pipelined next, then Disembargo with `senderLoopback` targeting the echo’s promised result, then a root read. That read must return 0. A proxy that shortens its own path has by then sent Carol a `senderLoopback` Disembargo, which she has not yet reflected, so Alice’s Disembargo targets a capability that is still under the proxy’s embargo. The proxy must keep the connection open and wait. No callback call may reach Alice while Carol holds the early next. Carol then sends each held next to the reflected export and reflects the proxy’s Disembargo. The two pipelined calls must reach the callback before the proxy sends Alice `receiverLoopback` with her ID, targeting export 7. They receive 40 and 41 in issue order, directly or with `takeFromOtherQuestion`. A final root read returns 0. A proxy whose echo Return carries its own export receives no Disembargo from Alice.

For `proxy disembargo-promise`, the schedule is the same, and Alice describes her callback as `senderPromise` 7. She never sends Resolve for it. The proxy’s embargoed capability then resolves to an import that stays a promise. The proxy must reflect Alice’s Disembargo once its own embargo lifts, without waiting for that promise to settle.

For `proxy disembargo-finish`, the schedule is that of `proxy disembargo`, and Alice sends Finish for the echo question with `releaseResultCaps = false` directly after her Disembargo and before the marker read. The proxy received both pipelined calls and the Disembargo while that question was open, so retiring the answer must not drop them. The proxy’s own embargo is still pending when Finish arrives. All later requirements are unchanged. A proxy whose echo Return carries its own export receives the Finish at the same point, after the second pipelined next.

## Results

The JSON report contains a suite version, case IDs, roles, individual verdicts, and counts. `pass` means the observed behavior met the case requirements. `fail` means a peer exited unsuccessfully, `timeout` means the deadline expired, and `error` indicates an execution problem such as a missing adapter executable. Filtered runs include both the selected denominator and the number of available cases. An expired deadline can be rerun with a longer timeout.
