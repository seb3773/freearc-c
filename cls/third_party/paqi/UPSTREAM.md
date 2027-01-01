# Upstream Vendoring Info

- Repository: https://github.com/baiango/paqi
- Pinned commit: `cc92e36216d67e7f84a2c48d8c4965aff37002a6` (2027-01-02)
- License: `MIT-0` (MIT No Attribution — see `LICENSE`)
- Included files: `src/{arith,codec,compact,counter,image,jpeg,mixer,model,tables,x86simd}.rs`
- Modifications:
  - Added minimal `Cargo.toml` depending only on `libm = "0.2"` (dropped `image` crate).
  - Removed `load`/`from_dynamic`/`to_dynamic`/`png_bytes`/`save` from `src/image.rs` (only pure pixel container and reversible colour transforms retained).
  - Removed `av2.rs`, `avm_entropy.rs`, `cli.rs`, `main.rs`, and `src/bin/`.
  - Added minimal `src/lib.rs` re-exporting `codec`, `image`, and `jpeg` plus `hint_huge_pages` / `huge_zeroed_vec`.
  - Portability fix for baseline ARMv8.0-A (`aarch64-linux-gnu`): marked `crc32_hw`/`crc32_hw_qword` with `#[target_feature(enable = "crc")]` (already runtime-guarded) and added exact NEON `vmull_s8`+`vpaddlq_s16`+`vpaddq_s32` fallback in `tile14_sdot` when `not(target_feature = "dotprod")`.

