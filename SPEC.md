# Adapter contract, version 0.4

## Process and transport

The runner starts a new adapter process per case. File descriptors 0 and 1 refer to the same connected, full-duplex Unix stream socket. Read from stdin and write to stdout using ordinary unpacked Cap’n Proto stream framing and the two-party RPC protocol. An adapter may wrap fd 0 as a duplex socket. Stderr is available for diagnostics.

* `ADAPTER server` takes the two-party server side and exports a fresh root Node as bootstrap. Repeated bootstrap requests on that connection return references to the same root. Serve until peer disconnect, then exit successfully.
* `ADAPTER client CASE_PATH` takes the two-party client side, bootstraps a Node, interprets the named UTF-8 case file, checks every result, and exits. Exit zero on success and nonzero on an unexpected value, exception, or transport failure.

The harness records success only after both processes exit successfully. A timeout reports the last available diagnostics. Each test gets its own process pair so that one failed connection cannot affect subsequent cases.

## Application behavior

Each Node carries an immutable UInt32 value and a mutable UInt32 counter initialized to that value. The bootstrap Node has value zero. Its methods are defined in [conformance.capnp](schema/conformance.capnp).

* `branch(digit)` returns a child Node whose value is `(10 * parentValue + digit) mod 2^32`. For digit 255 the call succeeds and the child field is null.
* `read()` returns the receiving Node’s immutable value.
* `next()` returns the current counter and increments it modulo 2^32 when the call is delivered.
* `echo(node)` returns the capability passed to it.
* `invoke(node)` issues one `next()` on the argument at delivery of the outer call, then returns its result or propagates its failure.

## Case instructions

The first word of the header names the adapter role, either `caller` or `callee`. A second word selects a peer schedule. Caller adapters interpret the instructions the same way for all schedules. Each subsequent line is one instruction with decimal unsigned integer operands. Slot 0 holds the bootstrap capability.

| Instruction | Action |
| --- | --- |
| `branch SLOT DIGIT` | Issue the call on SLOT. Append its promised child to the slot table immediately. DIGIT fits in eight bits. |
| `read SLOT EXPECTED` | Issue a read on SLOT and expect the given UInt32 value. |
| `reject SLOT` | Issue a read on SLOT and expect a call failure. Exception text is implementation-specific. |
| `unknown SLOT` | The peer calls Node method ordinal 65535 on SLOT and expects an exception of type `unimplemented`. Used only with the plain `callee` header. |
| `unknown-child SLOT` | Like `unknown`, with a caller that expects a Node in pointer field 0 of the result. Append the promised Node immediately so later calls can target it while the parent is pending. Used only with the plain `callee` header. |
| `local VALUE` | Append a fresh caller-hosted Node with this initial value. |
| `echo SLOT ARG` | Call echo on SLOT with the capability in ARG. Append the promised Node to the slot table immediately. |
| `next SLOT EXPECTED` | Call next on SLOT and check its returned counter. |
| `invoke SLOT ARG EXPECTED` | Call invoke on SLOT with the capability in ARG. Check the returned callback value. |
| `await SLOT` | Wait for the branch or echo that created SLOT to return successfully. Keep using the original pipeline reference. Other outstanding calls can still be pending. For a local, bootstrap, or previously awaited slot, continue immediately. |
| `sync` | Check all outstanding call outcomes, including branch and echo completion. Keep the slots for subsequent instructions. |

Issue calls in script order through the implementation’s public RPC API. A batch ends at `sync` or end of file. Within a batch, issue each call immediately. Only an explicit `await` waits for a particular reply. End of file implies a final sync.

## Wire observations

For plain `callee` cases, the C++ peer drives the script as a normal client and checks the outcomes. For `caller-chain`, the scripted peer answers bootstrap immediately, then holds every branch result until the terminal read arrives. It checks the method, digit, preceding question ID, and child pointer-field transform at each hop. It accepts either a direct call on the bootstrap export or a call pipelined on bootstrap, ignores no-op transforms, and uses question IDs chosen by the adapter. It then returns the actual values and waits for the adapter to finish its checks.

The plain `caller` header supports a single positive chain followed by one read. Plain `callee` files accept all instructions.

For `caller loopback`, the peer runs an ordinary C++ RPC server behind a gate on its incoming stream. It buffers echo until it observes a next targeting the echo’s promised answer, then delivers only echo. The client can receive the answer identifying its own Node while earlier next calls are still in transit. The script waits for echo, issues more next calls on the same slot, and issues an independent root read as a marker. Receipt of that read opens the gate and delivers all held messages in arrival order. The reported counter values reveal any overtaking. The client may keep proxying calls or shorten the path to its local Node. The callee variant uses a normal client with the same application workload. New wire assertions should identify which event opens a gate and which legal alternatives the assertion accepts. Every transport direction preserves message order.

For `caller reverse`, the peer accepts root `next`, `read`, and `reject` instructions. It waits for every call in a batch, computes counter values in call delivery order, then sends the replies in reverse order using the caller’s question IDs. A `reject` instruction makes that particular read return a `failed` exception. A later batch uses the same connection and counter.

For `callee reuse`, each batch contains a root branch and a read on its promised child. The peer keeps bootstrap question 0 open, assigns question 1 to the branch and question 2 to the read, and sends both calls before waiting. It accepts the two returns in either order, checks the child and its value, and sends Finish for both questions before reusing their IDs in the next batch.

For `caller disconnect`, the peer answers a root read successfully. After the first sync it holds every read in the next batch. Receipt of the last read closes the socket with all those questions outstanding. The caller must observe a failure for each one, sync, and observe another failure on the same root after disconnect. The peer sends no individual exceptions.

For `callee release`, the peer obtains three bootstrap references. It finishes each question with `releaseResultCaps = false` and calls `next` on the first reference. It then releases the first two references. When they share an export ID it sends one `Release` with count two. Otherwise it releases each ID separately. The second `next` uses the third reference and must observe the increment made by the first call.

## Results

The JSON report contains a suite version, case IDs, roles, individual verdicts, and counts. `pass` means the observed behavior met the case requirements. `fail` means a peer exited unsuccessfully, `timeout` means the deadline expired, and `error` indicates an execution problem such as a missing adapter executable. Filtered runs include both the selected denominator and the number of available cases. An expired deadline can be rerun with a longer timeout.
