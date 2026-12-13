# Cap’n Proto RPC conformance

Run a Cap’n Proto RPC implementation against an independent peer, as caller, as callee, and as a proxy between two connections. Each case gets fresh two-party connections and a deadline. The C++ peer exercises the application interface or drives the wire protocol directly. A small Python executable starts the processes and reports their verdicts.

## Run the suite

On a POSIX system, install CMake 3.16+, a C++17 compiler, Python 3.7+, the Cap’n Proto schema compiler, and the C++ RPC development libraries. The C++ peer has been tested with Cap’n Proto C++ 1.1.0.

```sh
cmake -S . -B build
cmake --build build -j
build/rpc-conformance --adapter build/cpp-adapter
build/rpc-conformance --adapter build/cpp-adapter --case caller-chain --json
ctest --test-dir build --output-on-failure
```

To test the independent Rust adapter with its pinned dependencies, run these commands from the repository root.

```sh
cargo build --locked --manifest-path adapters/rust/Cargo.toml
build/rpc-conformance --adapter adapters/rust/target/debug/rust-adapter
```

To build the Go adapter with Go 1.23 or later, generate bindings from the shared schema and compile the adapter. The generator uses the same pinned module as the adapter.

```sh
adapters/go/generate.sh
(cd adapters/go && go build -o ../../build/go-adapter .)
build/rpc-conformance --adapter build/go-adapter
```

Use `--list` for case IDs, `--case ID` to select one or more, and `--timeout SECONDS` to adjust the per-case deadline. The exit status is zero when every selected case passes. JSON includes the suite version, available and selected counts, role totals, per-case status, and diagnostics on failure. C++ 1.1.0 passes all 46 cases in suite version 0.10. Rust capnp-rpc 0.28.5 with capnp 0.28.6 also passes all 46. Go v3.1.0-alpha.2 passes 37 of the 43 caller and callee cases, and its proxy mode has not been built or run. Go delivers the two calls out of order in `caller-tribble-resolve` and `caller-tribble-receiver-hosted`. It does not support redirected results in `caller-loopback-order`, `caller-redirected-result`, `callee-redirected-result`, and `callee-redirect-exception`.

## Add an implementation or case

An adapter needs the Node interface, a small caller that interprets case files, and a proxy mode that forwards calls to a second connection. Existing adapters can run new combinations of those operations. The adapter contract defines the transport, case instructions, and observables. The coverage ledger records what is exercised, what remains open, and the source of each regression candidate. [Adapter contract](SPEC.md) · [Application schema](schema/conformance.capnp) · [Coverage ledger](COVERAGE.md)

## License

Released under the [MIT License](LICENSE).
