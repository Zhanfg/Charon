# M04H-1: shadow observation of real ZRAM slots

This research slice leaves ordinary ZRAM as the sole owner of its data. It
does not select LZ4KD/LZ4KDS, publish Alias or Delta records, share bases,
change read/writeback/recompression behavior, or alter the disk format.

- Build with `CONFIG_ZRAM_CHARON_SDDC_EXPERIMENTAL=y` and
  `CONFIG_ZRAM_CHARON_SDDC_SHADOW=y` (both off by default). The root-only
  `charon_sddc_shadow` attribute is per device, defaults to zero, and is
  mutable only before disksize initialization. Reset clears opt-in and counters.
- After the ordinary write commits under the real slot lock, a bounded
  FIFO receives an index and epoch only. Domain zero denotes unknown
  ownership; it does not give permission to compare, retain or share
  data across slots. Do not infer owner MemCG from the workqueue task,
  an arbitrary BIO page, or the ZRAM device.
- Common slot free advances one of 256 bounded epochs. This covers
  replacement, discard, successful recompress and writeback, and
  swap-slot notification that actually invalidates a slot. Bucket
  collisions cause only false-stale drops; saturation disables the
  bucket rather than permitting ABA. No per-slot table entry grows.
- The worker snapshots only a current, ordinary in-memory compressed
  slot under its normal lock, via the baseline ZRAM reader. SAME, HUGE,
  WB and UNDER_WB are excluded. IDLE is not cleared by observation.
  It checks state again after unlocking and wiping its single scratch
  page. No observer job holds a handle, page or MemCG pointer; no bytes
  or fingerprints appear in telemetry.
- Queue insertion follows slot lock → observer lock. The worker releases
  the observer lock before taking a slot lock. Epoch lock is leaf-only.
  On reset, normal I/O quiesces through the existing device lifecycle;
  the observer is synchronously stopped before freeing the table, pool,
  scratch page or compressors. Worker does not acquire init_lock or
  allocate during a read. Root-only statistics are aggregate counters.

## Verification boundaries

`charon_zram_shadow` KUnit checks empty, ordinary, idle, excluded flags,
real free invalidation, bucket collision and saturation. Compile and run
the suite on ARM64 4 KiB; object compile alone is not a KUnit pass.
`tests/zram-shadow-smoke.c` is a guest PID 1 child: the VM command line
must contain `charon_sddc_test=1`. Run without host drives/shares or a
production swap device. It creates and removes one device through
`/sys/class/zram-control`, verifies matching major/minor, checks a
completed observer read, overwrite/discard/readback, rejected live
toggle and reset. No result from this fixture certifies concurrent
readers, active swapoff, MemCG restore, Alias/Delta or full ABI.

The next data-plane gate is explicit trusted ownership propagation
covering a full swap slot lifetime including teardown and writeback.
Until this is proven, there is no safe base-sharing or record-commit path.
