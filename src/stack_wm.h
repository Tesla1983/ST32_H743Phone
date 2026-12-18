#ifndef STACK_WM_H
#define STACK_WM_H

#include <stdint.h>

/* DTCM 主栈哨兵/水位：栈范围 [_heap0_end, _estack)，向下生长。
 * init 在 main 早期调用，sample 可在主循环与深层诊断函数里调用。 */
void stack_wm_init(void);
void stack_wm_sample(void);

extern volatile uint32_t g_stack_wm_min_free_bytes;
extern volatile uint32_t g_stack_wm_last_free_bytes;
extern volatile uint32_t g_stack_wm_samples;
extern volatile uint32_t g_stack_wm_overflow;

#endif
