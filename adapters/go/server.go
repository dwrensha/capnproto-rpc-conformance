package main

import (
	"context"
	"errors"
	"fmt"

	capnp "capnproto.org/go/capnp/v3"
)

// The generated local server dispatches calls serially unless a method calls Go().
type nodeServer struct {
	value, counter, sum uint32
	resolver            capnp.Resolver[Node]
	destination         Node
}

func newNode(value uint32) Node {
	return Node_ServerToClient(&nodeServer{value: value, counter: value})
}

func (n *nodeServer) Shutdown() {
	if n.resolver != nil {
		n.resolver.Reject(errors.New("resolver closed"))
	}
	n.destination.Release()
}

func (n *nodeServer) Branch(_ context.Context, c Node_branch) error {
	r, err := c.AllocResults()
	if err != nil {
		return err
	}
	digit := c.Args().Digit()
	if digit == 255 {
		return nil
	}
	return r.SetChild(newNode(10*n.value + uint32(digit)))
}

func (n *nodeServer) Read(_ context.Context, c Node_read) error {
	r, err := c.AllocResults()
	if err != nil {
		return err
	}
	r.SetValue(n.value)
	return nil
}

func (n *nodeServer) Next(_ context.Context, c Node_next) error {
	r, err := c.AllocResults()
	if err != nil {
		return err
	}
	r.SetValue(n.counter)
	n.counter++
	return nil
}

func (n *nodeServer) Echo(_ context.Context, c Node_echo) error {
	r, err := c.AllocResults()
	if err != nil {
		return err
	}
	return r.SetNode(c.Args().Node().AddRef())
}

func (n *nodeServer) Invoke(ctx context.Context, c Node_invoke) error {
	f, free := c.Args().Node().Next(ctx, nil)
	defer free()
	c.Go() // The callback has been issued. Other invocations can now enter.
	v, err := f.Struct()
	if err != nil {
		return err
	}
	r, err := c.AllocResults()
	if err != nil {
		return err
	}
	r.SetValue(v.Value())
	return nil
}

func (n *nodeServer) Begin(_ context.Context, c Node_begin) error {
	if n.resolver != nil {
		return errors.New("resolution already pending")
	}
	r, err := c.AllocResults()
	if err != nil {
		return err
	}
	pending, resolver := capnp.NewLocalPromise[Node]()
	n.resolver = resolver
	n.destination.Release()
	n.destination = newNode(40)
	if err := r.SetPending(pending); err != nil {
		return err
	}
	return r.SetDestination(n.destination.AddRef())
}

func (n *nodeServer) Advance(_ context.Context, c Node_advance) error {
	if n.resolver == nil {
		return errors.New("no pending resolution")
	}
	resolver := n.resolver
	n.resolver = nil
	switch c.Args().Stage() {
	case Node_Stage_chain:
		pending, next := capnp.NewLocalPromise[Node]()
		n.resolver = next
		resolver.Fulfill(pending)
	case Node_Stage_fulfill:
		resolver.Fulfill(n.destination.AddRef())
	case Node_Stage_reject:
		resolver.Reject(errors.New("fixture rejection"))
	default:
		return fmt.Errorf("invalid resolution stage %d", c.Args().Stage())
	}
	return nil
}

func (n *nodeServer) Write(ctx context.Context, c Node_write) error {
	if c.Args().HasGate() {
		f, free := c.Args().Gate().Read(ctx, nil)
		defer free()
		if _, err := f.Struct(); err != nil {
			return err
		}
	}
	n.sum += c.Args().Amount()
	return nil
}

func (n *nodeServer) Total(_ context.Context, c Node_total) error {
	r, err := c.AllocResults()
	if err != nil {
		return err
	}
	r.SetValue(n.sum)
	return nil
}
