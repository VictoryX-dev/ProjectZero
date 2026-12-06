fn main() {
    // The schemas are embedded with include_str!; rebuild when they change.
    println!("cargo:rerun-if-changed=../../schemas/pz-config.schema.json");
    println!("cargo:rerun-if-changed=../../schemas/pz-capabilities.schema.json");
    tauri_build::build()
}
