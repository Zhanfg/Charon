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
toggle and reset. The same fixture now formats and activates only that
scratch device, forces actual anonymous swap with MADV_PAGEOUT, requires
both nonzero occupancy and nonresident pages, and checks all mapped bytes
first by page fault and then through swapoff on differently patterned data.
No result from this fixture certifies concurrent readers, MemCG teardown and
reuse, Alias/Delta or full ABI.

## M04H-2 ownership gate, 6.6.118

- Capture provenance only in the MM submission path while its anonymous
  swapcache folio's charge binding is stable, before folio_unlock() in
  swap_writepage_bdev_sync()/async() (mm/page_io.c). A live, pinned CSS can
  establish exact accounting identity; pin it while protection still holds.
  Do not infer it from io_cgrp_subsys, current, a raw BIO page at the driver,
  a recycled cgroup ID, or the online ancestor recorded by swap accounting.
- First research lane accepts only positively identified, direct synchronous
  single-base-page writes to the opted-in ZRAM device. Match lifetime-bound
  request identity, destination, aligned sector, length and slot epoch.
  Treat clones, splits, instrumentation-only markers, queued or ambiguous
  requests, partitions/stacked paths, root and missing or offline owners as
  unknown. A side table must be bounded and exhaust to normal I/O. A tag
  must never be interpreted as ownership on another request or slot.
- A MemCG can contain multiple Android apps. Matching CSS proves equal
  accounting only, not equal app identity or permission to share plaintext
  or fingerprints. Start with provenance counts only. Cross-slot sharing
  needs a separate trusted identity policy, including aliases through fork,
  shared anonymous memory and migration; no sharing if that cannot be proven.
- Bind any future owner token only to a completed ordinary slot update. Clear
  it on replacement, discard, free/notify and reset. A request and its slot
  may each keep a distinct ref; release them on every terminal path. Do not
  publish on WB/UNDER_WB, recompress, offline owner or stale generation in
  the first prototype. Nothing allocates or puts its final owner ref inside
  the slot or compression lock. Never alter struct bio, zram_table_entry or
  protected layouts just to carry a token; an API/KMI change needs review.
- Acceptance before publishing records: direct sync vs raw write and fallback;
  two siblings with identical contents and independent identities; two tasks
  with one MemCG and unverified app identity; cgroup teardown and numeric ID
  reuse; queued/delayed completion racing overwrite, discard, reset, swapoff
  and writeback; forced saturation/missing metadata. Check byte integrity and
  reference disposal under lockdep/KASAN; no IDs, addresses, fingerprints or
  page bytes in public telemetry.

Until these checks pass, the normal ZRAM object remains the sole stored
representation. The ownership gate described here is not implemented.


## Bounded native recompression experiment

With `CONFIG_ZRAM_MULTI_COMP` and `CONFIG_ZRAM_CHARON_SDDC_EXPERIMENTAL`,
`charon_recompress_scan_max` is a read-only feature check and reports 4096.
A privileged caller may bound a normal recompression request with both
`charon_scan_start=` (zero-based slot) and `charon_scan_slots=`. Both
are in 4 KiB slots on this branch. Omit both to retain the original
whole-device scan. The experiment rejects empty, partial, duplicate,
oversized and out-of-device ranges instead of broadening a scan.
A kernel built from this source without the experimental option rejects
the new attributes in a recompression request; an older kernel may ignore
unknown options, so test for the capability attribute before issuing them.

The cap bounds visited slots, not successful recompressions, latency or
CPU time. It adds no background task, common layout or storage format.
Native allocation-class admission, locking, readback and separate
writeback behavior remain in place. The guest fixture rejects invalid
requests, shrinks two disjoint windows independently, tests idempotence
when repeating a finished window, and verifies every page afterwards.


### Interrupt bounded scans

A pending signal stops an explicitly bounded request between slots, before
taking the next slot lock. The request returns EINTR without rolling back
completed slots. The same range can be submitted again; already-recompressed
slots remain coherent. A legacy request without the bounded pair is unchanged.
This does not impose a wall-time limit on one slot, start background work,
or expose counters or ownership. This behavior stays on the experimental branch.


### Age-filtered bounded recompression

With the existing, optional `CONFIG_ZRAM_TRACK_ENTRY_ACTIME`, experimental
`charon_recompress_idle_age_max` announces a seconds-based filter. A
`recompress` request may supply `charon_idle_age_sec=1..86400` only alongside
both range fields and `type=idle` or `type=huge_idle`. It uses last application
access under the slot lock rather than the global `idle` scan and skips
unknown or recent access times. It does not mark other slots idle or start
background work. The existing access time is preserved by age-filtered
recompression, including successful replacement. The legacy path is unchanged.
The optional access tracking costs an 8-byte timestamp per slot (plus possible
layout padding); this experiment must not enable it in the production config.


### Read-only backing account (M04I experiment)

`charon_meta_stat` shows allocated slot count, actual compiled entry size,
the timestamp member size per slot, table payload and page-rounded table backing,
and zsmalloc backing as seen by `mm_stat`. With shadow active, it also reports
the allocator-reported shadow slab object size, the embedded queue payload
(a subset of that slab, not an additional allocation), and one scratch page.
Before initialization and after reset all device backing values are zero; entry
and timestamp member sizes still describe the built layout. All values are
aggregate. This is not a physical-total claim: it excludes allocator bookkeeping,
workqueue objects, compressor contexts and streams, page tables, and any
future base pool or record format. No accounting option is on by default.
