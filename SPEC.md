# Adapter contract, version 0.1

## Process and transport

The runner starts a new adapter process per case. File descriptors 0 and 1 refer to the same connected, full-duplex Unix stream socket. Read from stdin and write to stdout using ordinary unpacked Cap’n Proto stream framing and the two-party RPC protocol. An adapter may wrap fd 0 as a duplex socket. Stderr is available for diagnostics.

* `ADAPTER server` takes the two-party server side and exports a fresh root Node as bootstrap. Serve until peer disconnect, then exit successfully.
* `ADAPTER client CASE_PATH` takes the two-party client side, bootstraps a Node, interprets the named UTF-8 case file, checks every result, and exits. Exit zero on success and nonzero on an unexpected value, exception, or transport failure.

The harness records success only after both processes exit successfully. A timeout reports the last available diagnostics. Each test gets its own process pair so that one failed connection cannot affect subsequent cases.

## Application behavior

A Node carries an immutable unsigned 32-bit value. The bootstrap Node has value zero. Its methods are defined in [conformance.capnp](schema/conformance.capnp).

* `branch(digit)` returns a child Node whose value is `(10 * parentValue + digit) mod 2^32`. For digit 255 the call succeeds and the child field is null.
* `read()` returns the receiving Node’s value.

## Case instructions

The first line is the adapter role, either `caller` or `callee`. Each subsequent line is one instruction with decimal unsigned integer operands. Slot 0 holds the bootstrap capability.

| Instruction | Action |
| --- | --- |
| `branch SLOT DIGIT` | Issue the call on SLOT. Append its promised child to the slot table immediately. DIGIT fits in eight bits. |
| `read SLOT EXPECTED` | Issue a read on SLOT and expect the given UInt32 value. |
| `reject SLOT` | Issue a read on SLOT and expect a call failure. Exception text is implementation-specific. |
| `sync` | Wait for all previously issued branches to succeed and check all outstanding read outcomes. Keep the slots for subsequent instructions. |

Issue calls in script order through the implementation’s public RPC API. A batch ends at `sync` or end of file. Within a batch, issue the dependent calls before waiting for any replies. End of file implies a final sync.

## Wire observations

For callee cases, the C++ peer drives the script as a normal client and checks the outcomes. For `caller-chain`, the scripted peer answers bootstrap immediately, then holds every branch result until the terminal read arrives. It checks the method, digit, preceding question ID, and child pointer-field transform at each hop. It accepts either a direct call on the bootstrap export or a call pipelined on bootstrap, ignores no-op transforms, and uses question IDs chosen by the adapter. It then returns the actual values and waits for the adapter to finish its checks.

The gated peer currently supports caller files consisting of a single positive chain followed by one read. Callee files accept all four instructions. New wire assertions should identify which event opens a gate and which legal alternatives the assertion accepts. Every transport direction preserves message order.

## Results

The JSON report contains a suite version, case IDs, roles, individual verdicts, and counts. `pass` means the observed behavior met the case requirements. `fail` means a peer exited unsuccessfully, `timeout` means the deadline expired, and `error` indicates an execution problem such as a missing adapter executable. Filtered runs include both the selected denominator and the number of available cases. An expired deadline can be rerun with a longer timeout.
