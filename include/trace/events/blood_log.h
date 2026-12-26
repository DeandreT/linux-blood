/* SPDX-License-Identifier: GPL-2.0-only */
#undef TRACE_SYSTEM
#define TRACE_SYSTEM blood_log

#if !defined(_TRACE_BLOOD_LOG_H) || defined(TRACE_HEADER_MULTI_READ)
#define _TRACE_BLOOD_LOG_H

#include <linux/tracepoint.h>

TRACE_EVENT(blood_log_emit,
	TP_PROTO(u32 site, u32 line, u8 op, s32 value, u32 seq),
	TP_ARGS(site, line, op, value, seq),
	TP_STRUCT__entry(
		__field(u32, site)
		__field(u32, line)
		__field(u8, op)
		__field(s32, value)
		__field(u32, seq)
	),
	TP_fast_assign(
		__entry->site = site;
		__entry->line = line;
		__entry->op = op;
		__entry->value = value;
		__entry->seq = seq;
	),
	TP_printk("site=%u line=%u op=%u value=%d seq=%u",
		  __entry->site, __entry->line, __entry->op,
		  __entry->value, __entry->seq)
);

#endif
#include <trace/define_trace.h>
