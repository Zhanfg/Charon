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

#endif /* _TRACE_CHARON_KCOMPRESSD_H */

#include <trace/define_trace.h>
