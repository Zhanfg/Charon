/* SPDX-License-Identifier: GPL-2.0-only */
#undef TRACE_SYSTEM
#define TRACE_SYSTEM charon_kcompressd

#if !defined(_TRACE_CHARON_KCOMPRESSD_H) || defined(TRACE_HEADER_MULTI_READ)
#define _TRACE_CHARON_KCOMPRESSD_H

#include <linux/tracepoint.h>

/* Emitted after the original synchronous path completes a full-pool fallback. */
TRACE_EVENT(charon_kcompressd_sync_fallback,
	TP_PROTO(int error),
	TP_ARGS(error),
	TP_STRUCT__entry(
		__field(int, error)
	),
	TP_fast_assign(
		__entry->error = error;
	),
	TP_printk("error=%d", __entry->error)
);

/* Trace the folio while it is still held in writeback by the completion. */
TRACE_EVENT(charon_kcompressd_write_done,
	TP_PROTO(sector_t sector, int error, bool dirty, bool reclaim, bool writeback),
	TP_ARGS(sector, error, dirty, reclaim, writeback),
	TP_STRUCT__entry(
		__field(sector_t, sector)
		__field(int, error)
		__field(bool, dirty)
		__field(bool, reclaim)
		__field(bool, writeback)
	),
	TP_fast_assign(
		__entry->sector = sector;
		__entry->error = error;
		__entry->dirty = dirty;
		__entry->reclaim = reclaim;
		__entry->writeback = writeback;
	),
	TP_printk("sector=%llu error=%d dirty=%u reclaim=%u writeback=%u",
		  (unsigned long long)__entry->sector, __entry->error,
		  __entry->dirty, __entry->reclaim, __entry->writeback)
);

#endif /* _TRACE_CHARON_KCOMPRESSD_H */

#include <trace/define_trace.h>
