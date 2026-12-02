package main

import (
	"context"
	"fmt"
	"strconv"
	"strings"

	capnp "capnproto.org/go/capnp/v3"
	"capnproto.org/go/capnp/v3/rpc"
)

type slot struct {
	node   Node
	answer *capnp.Future
}

func (s *slot) await() error {
	if s.answer == nil {
		return nil
	}
	_, err := s.answer.Ptr()
	s.answer = nil
	return err
}

func checkValue[T interface{ Value() uint32 }](read func() (T, error), expected uint32, reject bool, line string) func() error {
	return func() error {
		v, err := read()
		if reject && err != nil {
			return nil
		}
		if err != nil {
			return fmt.Errorf("%s: %w", line, err)
		}
		if reject || v.Value() != expected {
			return fmt.Errorf("%s: received %d", line, v.Value())
		}
		return nil
	}
}

func runClient(ctx context.Context, conn *rpc.Conn, root Node, script string) (err error) {
	lines := strings.Split(strings.TrimSpace(script), "\n")
	header := strings.Fields(lines[0])
	if len(header) == 0 || header[0] != "caller" {
		return fmt.Errorf("expected caller case")
	}
	slots := []slot{{node: root}}
	var releases []capnp.ReleaseFunc
	defer func() {
		if err != nil {
			conn.Close()
		}
		for i := 1; i < len(slots); i++ {
			slots[i].node.Release()
		}
		for _, release := range releases {
			release()
		}
	}()
	var checks []func() error
	syncBatch := func() error {
		for _, check := range checks {
			if err := check(); err != nil {
				return err
			}
		}
		checks = nil
		for i := range slots {
			if err := slots[i].await(); err != nil {
				return err
			}
		}
		return nil
	}
	arity := map[string]int{"sync": 0, "local": 1, "await": 1, "reject": 1, "begin": 1, "branch": 2, "read": 2, "next": 2, "echo": 2, "echo-next": 3, "reflect-echo": 1, "discard-echo": 2, "advance": 2, "invoke": 3}
	for _, line := range lines[1:] {
		fields := strings.Fields(line)
		if len(fields) == 0 {
			return fmt.Errorf("empty instruction")
		}
		op := fields[0]
		n, ok := arity[op]
		if !ok || len(fields) != n+1 {
			return fmt.Errorf("invalid instruction %q", line)
		}
		var args [3]uint32
		for i, operand := range fields[1:] {
			if op == "advance" && i == 1 {
				break
			}
			v, err := strconv.ParseUint(operand, 10, 32)
			if err != nil {
				return fmt.Errorf("%s: %w", line, err)
			}
			args[i] = uint32(v)
		}
		if op == "sync" {
			if err := syncBatch(); err != nil {
				return err
			}
			continue
		}
		if op == "local" {
			slots = append(slots, slot{node: newNode(args[0])})
			continue
		}
		if uint64(args[0]) >= uint64(len(slots)) {
			return fmt.Errorf("%s: unknown slot", line)
		}
		src := &slots[args[0]]
		if (op == "echo" || op == "echo-next" || op == "discard-echo" || op == "invoke") && uint64(args[1]) >= uint64(len(slots)) {
			return fmt.Errorf("%s: unknown argument slot", line)
		}
		switch op {
		case "await":
			if err := src.await(); err != nil {
				return err
			}
		case "begin":
			f, free := src.node.Begin(ctx, nil)
			releases = append(releases, free)
			r, err := f.Struct()
			if err != nil {
				return err
			}
			slots = append(slots, slot{node: r.Pending().AddRef()}, slot{node: r.Destination().AddRef()})
		case "advance":
			stage := Node_StageFromString(fields[2])
			if stage.String() != fields[2] {
				return fmt.Errorf("%s: unknown stage", line)
			}
			f, free := src.node.Advance(ctx, func(p Node_advance_Params) error { p.SetStage(stage); return nil })
			releases = append(releases, free)
			if _, err := f.Struct(); err != nil {
				return err
			}
		case "branch":
			if args[1] > 255 {
				return fmt.Errorf("%s: expected UInt8", line)
			}
			f, free := src.node.Branch(ctx, func(p Node_branch_Params) error { p.SetDigit(uint8(args[1])); return nil })
			releases = append(releases, free)
			slots = append(slots, slot{f.Child().AddRef(), f.Future})
		case "read", "reject":
			f, free := src.node.Read(ctx, nil)
			releases = append(releases, free)
			checks = append(checks, checkValue(f.Struct, args[1], op == "reject", line))
		case "next":
			f, free := src.node.Next(ctx, nil)
			releases = append(releases, free)
			checks = append(checks, checkValue(f.Struct, args[1], false, line))
		case "reflect-echo":
			pending, resolver := capnp.NewLocalPromise[Node]()
			defer pending.Release()
			echo, free := src.node.Echo(ctx, func(p Node_echo_Params) error { return p.SetNode(pending.AddRef()) })
			releases = append(releases, free)
			marker, done := root.Read(ctx, nil)
			err := checkValue(marker.Struct, 0, false, line)()
			done()
			if err != nil {
				resolver.Reject(err)
				return err
			}
			resolver.Fulfill(src.node.AddRef())
			slots = append(slots, slot{echo.Node().AddRef(), echo.Future})
		case "echo-next":
			arg := slots[args[1]].node
			echo, free := src.node.Echo(ctx, func(p Node_echo_Params) error { return p.SetNode(arg.AddRef()) })
			early, freeEarly := echo.Node().Next(ctx, nil)
			releases = append(releases, free, freeEarly)
			returned, err := echo.Struct()
			if err != nil {
				return err
			}
			if err := checkValue(early.Struct, args[2], false, line)(); err != nil {
				return err
			}
			later, freeLater := returned.Node().Next(ctx, nil)
			releases = append(releases, freeLater)
			if err := checkValue(later.Struct, args[2]+1, false, line)(); err != nil {
				return err
			}
		case "discard-echo":
			pending, cancel := context.WithCancel(ctx)
			arg := slots[args[1]].node
			_, free := src.node.Echo(pending, func(p Node_echo_Params) error { return p.SetNode(arg.AddRef()) })
			marker, done := root.Read(ctx, nil)
			r, err := marker.Struct()
			if err == nil && r.Value() != 0 {
				err = fmt.Errorf("wrong root marker value")
			}
			done()
			cancel()
			free()
			if err != nil {
				return err
			}
		case "echo":
			arg := slots[args[1]].node
			f, free := src.node.Echo(ctx, func(p Node_echo_Params) error { return p.SetNode(arg.AddRef()) })
			releases = append(releases, free)
			slots = append(slots, slot{f.Node().AddRef(), f.Future})
		case "invoke":
			arg := slots[args[1]].node
			f, free := src.node.Invoke(ctx, func(p Node_invoke_Params) error { return p.SetNode(arg.AddRef()) })
			releases = append(releases, free)
			checks = append(checks, checkValue(f.Struct, args[2], false, line))
		}
	}
	return syncBatch()
}
