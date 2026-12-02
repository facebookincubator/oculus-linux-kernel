#undef TRACE_SYSTEM
#define TRACE_SYSTEM nvt_touch

#if !defined(_TRACE_NVT_TOUCH_H) || defined(TRACE_HEADER_MULTI_READ)
#define _TRACE_NVT_TOUCH_H

#include <linux/tracepoint.h>

TRACE_EVENT(nvt_irq_enter,
	TP_PROTO(int irq),
	TP_ARGS(irq),
	TP_STRUCT__entry(
		__field(int, irq)
	),
	TP_fast_assign(
		__entry->irq = irq;
	),
	TP_printk("irq=%d", __entry->irq)
);

TRACE_EVENT(nvt_i2c_read_start,
	TP_PROTO(int len),
	TP_ARGS(len),
	TP_STRUCT__entry(
		__field(int, len)
	),
	TP_fast_assign(
		__entry->len = len;
	),
	TP_printk("len=%d", __entry->len)
);

TRACE_EVENT(nvt_i2c_read_done,
	TP_PROTO(int ret),
	TP_ARGS(ret),
	TP_STRUCT__entry(
		__field(int, ret)
	),
	TP_fast_assign(
		__entry->ret = ret;
	),
	TP_printk("ret=%d", __entry->ret)
);

TRACE_EVENT(nvt_process_touch_start,
	TP_PROTO(int dummy),
	TP_ARGS(dummy),
	TP_STRUCT__entry(
		__field(int, dummy)
	),
	TP_fast_assign(
		__entry->dummy = dummy;
	),
	TP_printk("start=%d", __entry->dummy)
);

TRACE_EVENT(nvt_process_touch_done,
	TP_PROTO(int dummy),
	TP_ARGS(dummy),
	TP_STRUCT__entry(
		__field(int, dummy)
	),
	TP_fast_assign(
		__entry->dummy = dummy;
	),
	TP_printk("done=%d", __entry->dummy)
);

TRACE_EVENT(nvt_irq_exit,
	TP_PROTO(int irq),
	TP_ARGS(irq),
	TP_STRUCT__entry(
		__field(int, irq)
	),
	TP_fast_assign(
		__entry->irq = irq;
	),
	TP_printk("irq=%d", __entry->irq)
);

#endif /* _TRACE_NVT_TOUCH_H */

#undef TRACE_INCLUDE_PATH
#define TRACE_INCLUDE_PATH ../meta/kernel_modules/touch_novatek
#undef TRACE_INCLUDE_FILE
#define TRACE_INCLUDE_FILE trace_nvt_touch
#include <trace/define_trace.h>
