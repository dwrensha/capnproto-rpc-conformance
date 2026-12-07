use capnp_rpc::{RpcSystem, rpc_twoparty_capnp::Side, twoparty};
use futures::channel::oneshot;
use futures::future::LocalBoxFuture;
use futures::{AsyncReadExt, FutureExt, TryFutureExt};
use std::cell::{Cell, RefCell};
use std::error::Error;
use std::os::fd::{AsFd, BorrowedFd};
use std::os::unix::net::UnixStream;
use std::rc::Rc;
use tokio_util::compat::TokioAsyncReadCompatExt;

capnp::generated_code!(pub mod conformance_capnp);
use conformance_capnp::node;

struct Node {
    value: u32,
    counter: Cell<u32>,
    sum: Cell<u32>,
    resolution: RefCell<Option<Resolution>>,
}

type Sender = oneshot::Sender<capnp::Result<node::Client>>;
struct Resolution {
    sender: Sender,
    destination: node::Client,
}

fn pending_node() -> (Sender, node::Client) {
    let (tx, rx) = oneshot::channel();
    let client = capnp_rpc::new_future_client(async move {
        rx.await
            .map_err(|_| capnp::Error::failed("resolver dropped".into()))?
    });
    (tx, client)
}

fn make_node(value: u32) -> node::Client {
    capnp_rpc::new_client(Node {
        value,
        counter: Cell::new(value),
        sum: Cell::new(0),
        resolution: RefCell::new(None),
    })
}

impl node::Server for Node {
    async fn begin(
        self: Rc<Self>,
        _: node::BeginParams,
        mut results: node::BeginResults,
    ) -> capnp::Result<()> {
        if self.resolution.borrow().is_some() {
            return Err(capnp::Error::failed("resolution already pending".into()));
        }
        let (sender, pending) = pending_node();
        let destination = make_node(40);
        results.get().set_pending(pending);
        results.get().set_destination(destination.clone());
        *self.resolution.borrow_mut() = Some(Resolution {
            sender,
            destination,
        });
        Ok(())
    }

    async fn advance(
        self: Rc<Self>,
        params: node::AdvanceParams,
        _: node::AdvanceResults,
    ) -> capnp::Result<()> {
        let stage = params.get()?.get_stage()?;
        let Resolution {
            sender,
            destination,
        } = self
            .resolution
            .borrow_mut()
            .take()
            .ok_or_else(|| capnp::Error::failed("no pending resolution".into()))?;
        let result = match stage {
            node::Stage::Chain => {
                let (next, pending) = pending_node();
                *self.resolution.borrow_mut() = Some(Resolution {
                    sender: next,
                    destination,
                });
                Ok(pending)
            }
            node::Stage::Fulfill => Ok(destination),
            node::Stage::Reject => Err(capnp::Error::failed("fixture rejection".into())),
        };
        let _ = sender.send(result);
        Ok(())
    }

    async fn write(self: Rc<Self>, params: node::WriteParams) -> capnp::Result<()> {
        let p = params.get()?;
        if p.has_gate() {
            p.get_gate()?.read_request().send().promise.await?;
        }
        self.sum.set(self.sum.get().wrapping_add(p.get_amount()));
        Ok(())
    }

    async fn total(
        self: Rc<Self>,
        _: node::TotalParams,
        mut results: node::TotalResults,
    ) -> capnp::Result<()> {
        results.get().set_value(self.sum.get());
        Ok(())
    }
    async fn branch(
        self: Rc<Self>,
        params: node::BranchParams,
        mut results: node::BranchResults,
    ) -> capnp::Result<()> {
        let digit = params.get()?.get_digit();
        if digit != 255 {
            let value = self.value.wrapping_mul(10).wrapping_add(u32::from(digit));
            results.get().set_child(make_node(value));
        }
        Ok(())
    }

    async fn read(
        self: Rc<Self>,
        _: node::ReadParams,
        mut results: node::ReadResults,
    ) -> capnp::Result<()> {
        results.get().set_value(self.value);
        Ok(())
    }

    async fn next(
        self: Rc<Self>,
        _: node::NextParams,
        mut results: node::NextResults,
    ) -> capnp::Result<()> {
        let value = self.counter.get();
        self.counter.set(value.wrapping_add(1));
        results.get().set_value(value);
        Ok(())
    }

    async fn echo(
        self: Rc<Self>,
        params: node::EchoParams,
        mut results: node::EchoResults,
    ) -> capnp::Result<()> {
        results.get().set_node(params.get()?.get_node()?);
        Ok(())
    }

    async fn invoke(
        self: Rc<Self>,
        params: node::InvokeParams,
        mut results: node::InvokeResults,
    ) -> capnp::Result<()> {
        let reply = params
            .get()?
            .get_node()?
            .next_request()
            .send()
            .promise
            .await?;
        results.get().set_value(reply.get()?.get_value());
        Ok(())
    }
}

/// Root of the proxy role. Each call goes on to the back connection's bootstrap.
struct Proxy {
    back: node::Client,
}

impl node::Server for Proxy {
    async fn read(
        self: Rc<Self>,
        _: node::ReadParams,
        mut results: node::ReadResults,
    ) -> capnp::Result<()> {
        let reply = self.back.read_request().send().promise.await?;
        results.get().set_value(reply.get()?.get_value());
        Ok(())
    }

    async fn echo(
        self: Rc<Self>,
        params: node::EchoParams,
        mut results: node::EchoResults,
    ) -> capnp::Result<()> {
        let mut request = self.back.echo_request();
        request.get().set_node(params.get()?.get_node()?);
        let call = request.send();
        // Calls pipelined on this answer travel on without waiting for the back.
        results.get().set_node(call.pipeline.get_node());
        results.set_pipeline()?;
        results
            .get()
            .set_node(call.promise.await?.get()?.get_node()?);
        Ok(())
    }
}

struct Slot {
    node: node::Client,
    answer: Option<LocalBoxFuture<'static, capnp::Result<()>>>,
}

impl Slot {
    async fn wait(&mut self) -> capnp::Result<()> {
        if let Some(answer) = self.answer.take() {
            answer.await?;
        }
        Ok(())
    }
}

async fn run_client(root: node::Client, path: &str) -> Result<(), Box<dyn Error>> {
    let script = std::fs::read_to_string(path)?;
    let mut lines = script.lines();
    // Peer scheduling options after the role do not affect the client workload.
    if lines
        .next()
        .and_then(|header| header.split_whitespace().next())
        != Some("caller")
    {
        return Err("expected caller case".into());
    }
    let mut slots = vec![Slot {
        node: root,
        answer: None,
    }];
    let actions: Vec<_> = lines.collect();
    for batch in actions.split(|line| *line == "sync") {
        run_batch(&mut slots, batch).await?;
    }
    Ok(())
}

async fn run_batch(slots: &mut Vec<Slot>, actions: &[&str]) -> Result<(), Box<dyn Error>> {
    let mut checks = Vec::new();
    for line in actions {
        let fields: Vec<_> = line.split_whitespace().collect();
        let node = |index: &str| -> Result<_, Box<dyn Error>> {
            Ok(slots
                .get(index.parse::<usize>()?)
                .ok_or("unknown slot")?
                .node
                .clone())
        };
        match fields.as_slice() {
            ["begin", source] => {
                let reply = node(source)?.begin_request().send().promise.await?;
                let result = reply.get()?;
                for cap in [result.get_pending()?, result.get_destination()?] {
                    slots.push(Slot {
                        node: cap,
                        answer: None,
                    });
                }
            }
            ["advance", source, stage] => {
                let mut req = node(source)?.advance_request();
                req.get().set_stage(match *stage {
                    "chain" => node::Stage::Chain,
                    "fulfill" => node::Stage::Fulfill,
                    "reject" => node::Stage::Reject,
                    _ => return Err(format!("invalid stage: {stage}").into()),
                });
                req.send().promise.await?;
            }
            ["local", value] => slots.push(Slot {
                node: make_node(value.parse()?),
                answer: None,
            }),
            ["await", source] => {
                slots
                    .get_mut(source.parse::<usize>()?)
                    .ok_or("unknown slot")?
                    .wait()
                    .await?
            }
            ["branch", source, digit] => {
                let mut request = node(source)?.branch_request();
                request.get().set_digit(digit.parse()?);
                let reply = request.send();
                slots.push(Slot {
                    node: reply.pipeline.get_child(),
                    answer: Some(reply.promise.map_ok(drop).boxed_local()),
                });
            }
            ["reflect-echo", source] => {
                let destination = node(source)?;
                let (resolver, pending) = pending_node();
                let mut request = destination.echo_request();
                request.get().set_node(pending);
                let echo = request.send();
                let marker = node("0")?.read_request().send().promise.await?;
                if marker.get()?.get_value() != 0 {
                    return Err("wrong root marker value".into());
                }
                resolver
                    .send(Ok(destination))
                    .map_err(|_| "exported promise dropped")?;
                slots.push(Slot {
                    node: echo.pipeline.get_node(),
                    answer: Some(echo.promise.map_ok(drop).boxed_local()),
                });
            }
            ["echo-next", source, arg, expected] => {
                let expected: u32 = expected.parse()?;
                let mut req = node(source)?.echo_request();
                req.get().set_node(node(arg)?);
                let echo = req.send();
                let early = echo.pipeline.get_node().next_request().send().promise;
                let returned = echo.promise.await?.get()?.get_node()?;
                let first = early.await?.get()?.get_value();
                let second = returned
                    .next_request()
                    .send()
                    .promise
                    .await?
                    .get()?
                    .get_value();
                if (first, second) != (expected, expected.wrapping_add(1)) {
                    return Err(format!("{line}: received {first}, {second}").into());
                }
            }
            ["discard-echo", source, arg] => {
                let mut request = node(source)?.echo_request();
                request.get().set_node(node(arg)?);
                let pending = request.send();
                let marker = node("0")?.read_request().send().promise.await?;
                if marker.get()?.get_value() != 0 {
                    return Err("wrong root marker value".into());
                }
                drop(pending);
            }
            ["echo", source, arg] => {
                let mut request = node(source)?.echo_request();
                request.get().set_node(node(arg)?);
                let reply = request.send();
                slots.push(Slot {
                    node: reply.pipeline.get_node(),
                    answer: Some(reply.promise.map_ok(drop).boxed_local()),
                });
            }
            ["read", source, _] | ["reject", source] => {
                let reply = node(source)?.read_request().send().promise;
                let expected = fields
                    .get(2)
                    .map(|value| value.parse::<u32>())
                    .transpose()?;
                checks.push((
                    reply.map(|r| Ok(r?.get()?.get_value())).boxed_local(),
                    expected,
                    *line,
                ));
            }
            ["next", source, value] => {
                let reply = node(source)?.next_request().send().promise;
                checks.push((
                    reply.map(|r| Ok(r?.get()?.get_value())).boxed_local(),
                    Some(value.parse()?),
                    *line,
                ));
            }
            ["invoke", source, arg, value] => {
                let mut request = node(source)?.invoke_request();
                request.get().set_node(node(arg)?);
                let reply = request.send().promise;
                checks.push((
                    reply.map(|r| Ok(r?.get()?.get_value())).boxed_local(),
                    Some(value.parse()?),
                    *line,
                ));
            }
            _ => return Err(format!("invalid instruction: {line}").into()),
        }
    }
    futures::future::try_join_all(
        checks
            .into_iter()
            .map(|(reply, expected, line)| async move {
                let actual: capnp::Result<u32> = reply.await;
                match (actual, expected) {
                    (Ok(value), Some(expected)) if value == expected => Ok(()),
                    (Err(_), None) => Ok(()),
                    (actual, _) => {
                        Err::<(), Box<dyn Error>>(format!("{line}: received {actual:?}").into())
                    }
                }
            }),
    )
    .await?;
    for slot in slots {
        slot.wait().await?;
    }
    Ok(())
}

type Network =
    twoparty::VatNetwork<futures::io::ReadHalf<tokio_util::compat::Compat<tokio::net::UnixStream>>>;

fn connect(fd: BorrowedFd, side: Side) -> Result<Box<Network>, Box<dyn Error>> {
    let stream = UnixStream::from(fd.try_clone_to_owned()?);
    stream.set_nonblocking(true)?;
    let (reader, writer) = tokio::net::UnixStream::from_std(stream)?.compat().split();
    Ok(Box::new(twoparty::VatNetwork::new(
        reader,
        writer,
        side,
        Default::default(),
    )))
}

async fn run() -> Result<(), Box<dyn Error>> {
    let args: Vec<_> = std::env::args().skip(1).collect();
    let stdin = std::io::stdin();
    match args
        .iter()
        .map(String::as_str)
        .collect::<Vec<_>>()
        .as_slice()
    {
        ["server"] => {
            let root: node::Client = make_node(0);
            RpcSystem::new(connect(stdin.as_fd(), Side::Server)?, Some(root.client)).await?;
        }
        ["proxy"] => {
            // The runner provides the back connection as fd 3.
            let back = unsafe { BorrowedFd::borrow_raw(3) };
            let mut rpc = RpcSystem::new(connect(back, Side::Client)?, None);
            let back = rpc.bootstrap(Side::Server);
            tokio::task::spawn_local(rpc);
            let root: node::Client = capnp_rpc::new_client(Proxy { back });
            RpcSystem::new(connect(stdin.as_fd(), Side::Server)?, Some(root.client)).await?;
        }
        ["client", path] => {
            let mut rpc = RpcSystem::new(connect(stdin.as_fd(), Side::Client)?, None);
            let root = rpc.bootstrap(Side::Server);
            tokio::task::spawn_local(rpc);
            run_client(root, path).await?;
        }
        _ => return Err("usage: rust-adapter server | proxy | client CASE".into()),
    }
    Ok(())
}

fn main() -> Result<(), Box<dyn Error>> {
    let runtime = tokio::runtime::Builder::new_current_thread()
        .enable_io()
        .build()?;
    tokio::task::LocalSet::new().block_on(&runtime, run())
}
