# Charon Memory Preview 02 integration candidate

This is a source-only, non-flashable candidate. It does not alter the Preview 01 scope, the production LZ4 default, or any production protection. The target is Charon 6.6.118 on ARM64 with 4 KiB pages.

## Dependency and acceptance matrix

| Component | Pinned implementation/evidence | Candidate disposition |
| --- | --- | --- |
| SDDC base pool, observers and immutable records | Base `81cf4c6ffdc0267940cc2e02202c152800ddd7f0`, in Alias/Delta ancestry | Default off. Run matching KUnit for generations, refcount retirement, stale transactions, domains, capacity and rollback. |
| Alias | `26226941936a69ad0f46529b4abecee31344ba42`, ancestor of Delta | No-Swap, isolated zram1 only. Exact byte comparison, same native handle lifetime and reset required; do not infer physical savings from payload alone. |
| Sparse Delta and one/two read lanes | `18ffc5d59127508182f589b3d12cd9201350c7d4` | Separate no-Swap zram1 overlay. Experimental sparse-only decoder, opt-in lanes, bounded fixed slots; no application identity. Revalidate DENSE, EMPTY, SAME, HUGE refusals, failure rollback, concurrency, exact readback and allocation evidence. |
| ZMS framed, encrypted compressed writeback | `469503c6da10f48f3938fca29db17a8fe6d6a4f7`; framed implementation/paired read at common ancestor `f4797523b3eb0144e7256c910af65ac2394b7a51` | Separate dm-crypt + RAM + KUnit overlay. Validate packing, two-object reads, PEER lifetime, real EIO rollback, CRC rejection, CPU1 offline/online, reset. Not physical production UFS or plain backing support. |
| kcompressd | `cf9444cf0ca1fd483ab43a1fae9118fe309f7b3c` contains `fa286d12d17252e2b113921346c8ef69091bbb15` pressure branch | Separate true Swap overlay; exclude the optional synchronous owner probe (Kconfig incompatibility). Data exactness, bounded full-queue fallback, true BIO EIO and same-sector retry, swapoff overlap and CPU1 hotplug traces. No inheritance of earlier runtime or power claims. |

## Cumulative gates

Build each overlay from this same immutable source commit, plus an off/default baseline using the same Clang 18. Do not bundle incompatible overlays into one Image. Pin exact build control, Clang archive digest, final configurations and manifests. Archive and hash Image, Module.symvers, config, KUnit TAP, QEMU serial and allocation/sector evidence. Run a full linked ARM64 Image per overlay; retain exact no-Swap/SWAP/DM-CRYPT guards. Compare the default-off candidate with the same OEM reference and configuration for actual ABI/KMI, provider/module dependencies and protected structure layouts. Guest data integrity does not imply OEM ABI, device, production or flash acceptance. All historical results are per-lane baselines, not cumulative acceptance.

Halt at any failed or absent gate. Do not mix memory previews into the PJZ110 Preview 01 payload. Preserve ordinary LZ4; LZ4KDS default evaluation is later and requires real memory/latency/thermal/power and integrity evidence on the device.
