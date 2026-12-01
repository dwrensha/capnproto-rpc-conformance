use capnp_rpc::{RpcSystem, rpc_twoparty_capnp::Side, twoparty};
use futures::AsyncReadExt;
use std::error::Error;
use std::os::fd::AsFd;
use std::os::unix::net::UnixStream;
use std::rc::Rc;
use tokio_util::compat::TokioAsyncReadCompatExt;

capnp::generated_code!(pub mod conformance_capnp);
use conformance_capnp::node;

struct Node(u32);

impl node::Server for Node {
    async fn branch(
        self: Rc<Self>,
        params: node::BranchParams,
        mut results: node::BranchResults,
    ) -> capnp::Result<()> {
        let digit = params.get()?.get_digit();
        if digit != 255 {
            let value = self.0.wrapping_mul(10).wrapping_add(u32::from(digit));
            results.get().set_child(capnp_rpc::new_client(Node(value)));
        }
        Ok(())
    }

    async fn read(
        self: Rc<Self>,
        _: node::ReadParams,
        mut results: node::ReadResults,
    ) -> capnp::Result<()> {
        results.get().set_value(self.0);
        Ok(())
    }
}

async fn run_client(root: node::Client, path: &str) -> Result<(), Box<dyn Error>> {
    let script = std::fs::read_to_string(path)?;
    let mut lines = script.lines();
    if lines.next() != Some("caller") {
        return Err("expected caller case".into());
    }
    let mut slots = vec![root];
    let actions: Vec<_> = lines.collect();
    for batch in actions.split(|line| *line == "sync") {
        run_batch(&mut slots, batch).await?;
    }
    Ok(())
}

async fn run_batch(slots: &mut Vec<node::Client>, actions: &[&str]) -> Result<(), Box<dyn Error>> {
    let mut branches = Vec::new();
    let mut reads = Vec::new();
    for line in actions {
        let fields: Vec<_> = line.split_whitespace().collect();
        let source: usize = fields.get(1).ok_or("expected slot")?.parse()?;
        let node = slots.get(source).ok_or("unknown slot")?;
        match fields.as_slice() {
            ["branch", _, digit] => {
                let mut request = node.branch_request();
                request.get().set_digit(digit.parse()?);
                let reply = request.send();
                slots.push(reply.pipeline.get_child());
                branches.push(reply.promise);
            }
            ["read", _, value] => {
                reads.push((
                    node.read_request().send().promise,
                    Some(value.parse::<u32>()?),
                ));
            }
            ["reject", _] => reads.push((node.read_request().send().promise, None)),
            _ => return Err(format!("invalid instruction: {line}").into()),
        }
    }
    for (read, expected) in reads {
        match (read.await, expected) {
            (Ok(reply), Some(value)) if reply.get()?.get_value() == value => (),
            (Err(_), None) => (),
            _ => return Err(format!("read did not match {expected:?}").into()),
        }
    }
    for branch in branches {
        branch.await?;
    }
    Ok(())
}

async fn run() -> Result<(), Box<dyn Error>> {
    let args: Vec<_> = std::env::args().skip(1).collect();
    let side = match args.as_slice() {
        [role] if role == "server" => Side::Server,
        [role, _] if role == "client" => Side::Client,
        _ => return Err("usage: rust-adapter server | client CASE".into()),
    };
    let stream = UnixStream::from(std::io::stdin().as_fd().try_clone_to_owned()?);
    stream.set_nonblocking(true)?;
    let (reader, writer) = tokio::net::UnixStream::from_std(stream)?.compat().split();
    let network = twoparty::VatNetwork::new(reader, writer, side, Default::default());
    if side == Side::Server {
        let root: node::Client = capnp_rpc::new_client(Node(0));
        RpcSystem::new(Box::new(network), Some(root.client)).await?;
    } else {
        let mut rpc = RpcSystem::new(Box::new(network), None);
        let root = rpc.bootstrap(Side::Server);
        tokio::task::spawn_local(rpc);
        run_client(root, &args[1]).await?;
    }
    Ok(())
}

fn main() -> Result<(), Box<dyn Error>> {
    let runtime = tokio::runtime::Builder::new_current_thread()
        .enable_io()
        .build()?;
    tokio::task::LocalSet::new().block_on(&runtime, run())
}
