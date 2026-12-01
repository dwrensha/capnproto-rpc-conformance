fn main() {
    println!("cargo:rerun-if-changed=../../schema/conformance.capnp");
    capnpc::CompilerCommand::new()
        .src_prefix("../../schema")
        .file("../../schema/conformance.capnp")
        .run()
        .expect("compile conformance schema");
}
