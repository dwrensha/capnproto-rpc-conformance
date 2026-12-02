#!/bin/sh
set -eu
cd "$(dirname "$0")"
go mod download capnproto.org/go/capnp/v3
module=$(go list -m -f '{{.Dir}}' capnproto.org/go/capnp/v3)
tmp=$(mktemp -d)
trap 'rm -rf "$tmp"' EXIT
go build -o "$tmp/capnpc-go" capnproto.org/go/capnp/v3/capnpc-go
# Keep the shared schema usable by implementations without Go annotations installed.
sed '1a\
using Go = import "/go.capnp";\
$Go.package("main");\
$Go.import("example.org/capnproto-rpc-conformance/adapters/go");
' ../../schema/conformance.capnp > "$tmp/conformance.capnp"
capnp compile -I"$module/std" --src-prefix="$tmp" "-o$tmp/capnpc-go:." "$tmp/conformance.capnp"
