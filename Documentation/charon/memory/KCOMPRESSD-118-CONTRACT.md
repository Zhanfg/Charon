# M02: exact Charon 6.6.118 async swap-write audit

Scope: source audit only. Source tree `f4797523b3eb0144e7256c910af65ac2394b7a51`; the archived public 6.12 reference patch (SHA-256 `94f945253d2e5be360abb7f9346fb85902615f5b32433a8b8e69a450e0bcd5b2`) is not applied. This note does not change reclaim, default compression, or KMI.

| Observed in the pinned tree | Consequence for a smallest queue-backed experiment |
| --- | --- |
| [`swap_writepage`](../../../mm/page_io.c#L183) frees stale swap when possible, calls `arch_prepare_to_swap`, and may complete writeback directly on zswap success. | Leave all three before queue admission. Queue only the synchronous block branch, not zswap, filesystem swap, or pre-existing asynchronous I/O. Preserve vendor-hook selection. |
| [Synchronous path](../../../mm/page_io.c#L334) derives flags from the caller's `wbc`, associates the BIO with the folio's block-cgroup, accounts swapout, starts writeback and unlocks before I/O. | Never hand off a borrowed `wbc` or stack BIO. Freeze the flags, swap sector, and association while still in the caller; reserve bounded job capacity before altering folio state. On rejection take the exact existing synchronous path. Keep a folio reference across the handoff and account a submitted operation once. |
| [Shared completion](../../../mm/page_io.c#L34) re-dirties and clears reclaim state on write failure, then ends writeback. [Reclaim PAGE_SUCCESS](../../../mm/vmscan.c#L2134) separately checks `folio_test_writeback`. | Mark writeback before exposing an unlocked handed-off folio. Use the same completion on success/error and never count a queue admission as reclaimed. Confirm reclaim forward progress separately; no manual PF_MEMALLOC/PF_KSWAPD impersonation. |
| [Swap device pin](../../../mm/swapfile.c#L1459) guards device lifetime; [swapoff](../../../mm/swapfile.c#L2840) clears `SWP_WRITEOK`, unuses entries, then kills/waits on live pins before freeing tables. | Acquire a verified live device reference while the swapcache folio is locked; reject fresh work once admission observes writes disabled. Jobs holding pins must complete without waiting for swapoff, a frozen worker or an offlined CPU. End writeback and release refs on every terminal path, including backing error. No borrowed post-unlock swap metadata. |
| [Owner observation](../../../drivers/block/zram/zram_drv.c#L1762) records the submitting task; [lookup](../../../drivers/block/zram/zram_drv.c#L1845) requires that same task and the original direct BIO identity. | Do not carry the existing owner scope across a worker boundary or impersonate its submitter. An initial experimental fast path should decline admission when owner observation is enabled; it must not silently reassign the page's memory domain or claim full root-cgroup coverage. |
| The donor inserts its queue into `pglist_data` and assigns worker reclaim flags manually. | Do neither in the 6.6 series. Keep capacity and workers separate from vendor-visible structures. Start with a single disposable scratch ZRAM swapon and a bounded worker pool; refine CPU placement only once progress under hotplug and reserve pressure is measured. |

Minimum same-input controls before exposing the opt-in: exact anonymous page data, populated-queue swapoff and swapon replay, a full queue choosing the synchronous branch without double counting, live error/redirty accounting, per-worker forward progress during CPU hotplug, and proof that normal zswap/owner-enabled paths are not altered. The existing packed-writeback QEMU fixture is not proof of these swap-write conditions.

## First 6.6 research implementation

`CONFIG_CHARON_KCOMPRESSD_FIXTURE` defaults off. Even when built, it requires
`charon.kcompressd_fixture=1` at boot; use a disposable ARM64 guest only. It is
incompatible with `CONFIG_ZRAM_CHARON_SWAP_OWNER` and admits only single 4 KiB
pages written to whole `zram0` by the existing synchronous swap-device path
under background writeback. It preserves the original path for a full pool,
synchronous writeback, zswap, filesystem swap and other block devices.

Eight statically allocated jobs cover both pending and executing operations.
Each slot belongs to one of two unbound ordered reclaim-capable workqueues;
workers are not pinned, freezable, or assigned fake reclaim flags. In the
caller, the original op flags and blkcg association are copied to a persistent
BIO. The folio and swap-device pins survive until normal completion and BIO
cleanup. No `wbc` or caller identity is borrowed. The completed job releases its
slot last. A retired swap device stops new admissions once SWP_WRITEOK clears;
its last live reference still follows the original swap-device lifetime rules.

This is implementation, not runtime qualification. A dedicated guest must
prove both lanes actually execute, pool-full submissions use the fallback
without double counting, concurrent swapoff and reswapon, error/redirty
behavior and CPU hotplug; the earlier packed read tests are not evidence for
this queue. No default compressor, userspace, or on-device behavior is changed.
