package main

import (
	"context"
	"fmt"
	"os"

	capnp "capnproto.org/go/capnp/v3"
	"capnproto.org/go/capnp/v3/rpc"
)

func run(args []string) error {
	if len(args) == 1 && args[0] == "server" {
		conn := rpc.NewConn(rpc.NewStreamTransport(os.Stdin), &rpc.Options{BootstrapClient: capnp.Client(newNode(0))})
		<-conn.Done()
		return nil
	}
	if len(args) == 1 && args[0] == "proxy" {
		// The runner provides the back connection as fd 3.
		back := rpc.NewConn(rpc.NewStreamTransport(os.NewFile(3, "back")), nil)
		defer back.Close()
		root := back.Bootstrap(context.Background())
		front := rpc.NewConn(rpc.NewStreamTransport(os.Stdin), &rpc.Options{BootstrapClient: root})
		<-front.Done()
		return nil
	}
	if len(args) != 2 || args[0] != "client" {
		return fmt.Errorf("usage: go-adapter server | proxy | client CASE")
	}
	script, err := os.ReadFile(args[1])
	if err != nil {
		return err
	}
	conn := rpc.NewConn(rpc.NewStreamTransport(os.Stdin), nil)
	defer conn.Close()
	ctx := context.Background()
	root := Node(conn.Bootstrap(ctx))
	defer root.Release()
	return runClient(ctx, conn, root, string(script))
}

func main() {
	if err := run(os.Args[1:]); err != nil {
		fmt.Fprintln(os.Stderr, err)
		os.Exit(1)
	}
}
