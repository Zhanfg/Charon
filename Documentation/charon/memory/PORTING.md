# Memory porting checkpoints
## Async compression (kcompressd)
Target mm/page_io.c uses __swap_writepage(struct page *, ...) rather than the donor folio signature. The current zswap success branch explicitly starts and ends folio writeback; preserve it. Do not insert fields into pglist_data (contains Android OEM ABI fields). Prefer a separately allocated per-node queue, bounded two workers, admission only from kswapd on supported synchronous swap devices, explicit folio ref ownership, queue-full synchronous fallback, stop predicate and drain before teardown/swapoff. Preserve original reclaim accounting; no new PF_MEMALLOC/PF_KSWAPD behavior without validation. Verify hotplug, freeze, allocation failure, swapoff and I/O error.
## le9uo/UKSM
Target get_type_to_scan(lruvec, swappiness, tier_idx) differs from the donor MGLRU signature. Maintain original tier selection and emergency reclaim, default disabled. UKSM may change shared mm layout; do not bypass protected ABI gates.
## Compressed writeback
A research-only owner observation now snapshots the proven synchronous swap CSS serial before taking the slot lock, and records it under the lock at successful compressible-slot publication. A 32-record bounded cache associates exact slot and current epoch with the non-reusable token; a collision loses an observation, never grants ownership. Generic writes, root MemCG, retired scopes, and stale epochs are not eligible. The token is not an application identity or a future online guarantee; no IDs or data are exposed, only aggregate counts. No tagged-page packing, sharing or same-app acceptance is implemented. Do not accept based on the CSS serial alone.

The research-only ZWP1 layout prototype is a canonical little-endian 4 KiB block: 2–8 unique slots, contiguous non-overlapping payloads, exact codec priority/size, zero padding and a whole-block CRC32. The encoder validates all objects before touching a private bounce block; the lookup validates all entries before returning a pointer. This is not a persistent format, not an authenticity claim, and is only called by tests. Future writes need separate bounded entry references, domain-consistent pinning, slot-generation validation, an encrypted backing I/O commit boundary and rollback. No packed frame is published or written by the current driver. The test-only ownership helper converts a private writer credit to one per member only after a successful I/O result and caller-supplied slot validation; either failure drops the reservation without affecting slots. Before connecting I/O, add actual same-domain admission, ordered slot locks, and generation checks on the snapshotted slots. The test retains an independent reader until all member owners release.

Pinned ACK source patches 4922a3c and 40d1642 are preserved in upstream/. Current zram_table_entry union handle and ZRAM_WB/ZRAM_UNDER_WB state transitions require explicit compressed length and codec identity across read_from_bdev, writeback_store, zram_free_page and reset. First backport single compressed object readback and zero padding, then separately design multiple-object block packing. Keep immutable SDDC bases resident until no dependent refs; do not persist delta records until a durable validated format exists. Charge physical 4 KiB writes rather than payload bytes. Never publish new backing references until I/O success; stale generations must not replace new slot writes. Exact patch applicability report is patch-audit.json; a successful textual application is not ABI or runtime verification.


### M05A acceptance baseline

Before altering the writeback format, run a synthetic-page guest check using a
fresh dm-crypt target backed only by the guest's disposable RAM disk. Generate
the key inside the guest; never print it or persist it. Confirm quota refusal
leaves the original data, native writeback accounts one physical block, the
underlying RAM holds ciphertext rather than the original page, readback is
byte-exact, and overwrite plus reset releases the backing. This proves the
existing raw writeback path through an encrypted layer, not compressed writeback,
on-disk packing, device I/O injection, or production encryption configuration.


### M05A backing reference prerequisite

The optional research-only lifetime path borrows a backing block while the
original slot is locked, then keeps that block live until the child I/O completes
and before delivering the parent completion. Writer-side ownership references
and borrowed read references share the same array; the bitmap is cleared only
after the final reference. Existing raw representation, writeback accounting and
default configuration are otherwise unmodified. The array costs one refcount
per backing page and is capped at 4 MiB on this experimental path. This is not
compressed readback and requires independent KUnit, encrypted-guest and
teardown validation before considering any broader deployment.


### M05A single-object framed implementation (research only)

The separately compiled opt-in requires a live, single-target dm-crypt mapping
at pre-init enablement and before writeback. This is a format and deployment
check, not a security boundary against a privileged administrator replacing a
live DM table. No automatic backer is selected. The research guest holds its
own immutable, disposable encrypted RAM mapping for the entire trial.

A suitable ZRAM pool object is snapshotted under the original slot lock and
written as one zero-padded 4 KiB block with length, slot identity, codec
priority and compressed-payload CRC32. After success, only the original slot
transaction publishes size/priority; zero size remains the legacy raw format.
The child BIO retains the backing reference while its bounce data is decoded in
workqueue context. The original BIO completes only after decoding and cleanup.
This stores one object per physical block, not compression-based block packing.
The tests are experimental, default off; no persistent disk ABI or live
replacement of DM backing is supported.
