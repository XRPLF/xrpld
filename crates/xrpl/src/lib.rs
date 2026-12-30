#![cfg_attr(coverage_nightly, feature(coverage_attribute))]

// Links each crate, with the C++ functions of its cxx bridge, into this static library.
pub use rs_hello_world;
pub use rs_migrate;
pub use rs_recover;
pub use rs_shrincs;
pub use xrpl_wasm_testkit;
pub use xrpl_wasm_vm_ffi;
