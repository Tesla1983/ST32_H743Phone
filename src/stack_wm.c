#include "stack_wm.h"

#define STACK_WM_PATTERN 0xA5A5A5A5u

extern uint32_t _heap0_end[];   /* 栈底（低地址），链接脚本 = _estack - 32 KB */
extern uint32_t _estack[];      /* 栈顶（高地址） */

volatile uint32_t g_stack_wm_min_free_bytes = 0xFFFFFFFFu;
volatile uint32_t g_stack_wm_last_free_bytes = 0xFFFFFFFFu;
volatile uint32_t g_stack_wm_samples = 0;
volatile uint32_t g_stack_wm_saturated = 0;
volatile uint32_t g_stack_wm_overflow = 0;

static uint32_t s_wm_fill_end = 0u;   /* 哨兵填充上界，保留当前栈帧上方的 guard */

static uint32_t stack_wm_sp(void)
{
    uint32_t sp;
    __asm__ volatile ("mov %0, sp" : "=r" (sp));
    return sp;
}

void stack_wm_init(void)
{
    uint32_t *p, sp = stack_wm_sp();
    uint32_t bottom = (uint32_t)(uintptr_t)_heap0_end;
    uint32_t top = (uint32_t)(uintptr_t)_estack;

    if ((sp <= (bottom + 4096u)) || (sp >= top)) { g_stack_wm_overflow = 1u; return; }
    /* 留出 2 KB guard，绝不覆盖初始化函数/调用者的活动栈帧。 */
    s_wm_fill_end = sp - 2048u;
    for (p = _heap0_end; p < (uint32_t *)(uintptr_t)s_wm_fill_end; ++p) { *p = STACK_WM_PATTERN; }
    g_stack_wm_min_free_bytes = s_wm_fill_end - bottom;
    g_stack_wm_last_free_bytes = g_stack_wm_min_free_bytes;
    g_stack_wm_saturated = 1u;     /* 初始未使用到测量范围 */
    g_stack_wm_samples = 1u;
}

void stack_wm_sample(void)
{
    uint32_t *p;
    uint32_t bottom = (uint32_t)(uintptr_t)_heap0_end;
    uint32_t top = (uint32_t)(uintptr_t)_estack;
    uint32_t free_bytes;

    if (s_wm_fill_end == 0u) { return; }
    for (p = _heap0_end; p < (uint32_t *)(uintptr_t)s_wm_fill_end; ++p)
    {
        if (*p != STACK_WM_PATTERN) { break; }
    }
    free_bytes = (uint32_t)((uint32_t)(uintptr_t)p - bottom);
    g_stack_wm_last_free_bytes = free_bytes;
    if (free_bytes < g_stack_wm_min_free_bytes) { g_stack_wm_min_free_bytes = free_bytes; }

    /* 语义区分：
     *   扫描到填充上界都没碰到非哨兵 ⇒ saturated（余量≥测量上限，不是溢出）；
     *   哨兵被写到栈底，或当前 SP 已低到栈底 ⇒ 真正 overflow。 */
    if (p >= (uint32_t *)(uintptr_t)s_wm_fill_end) { g_stack_wm_saturated = 1u; }
    else { g_stack_wm_saturated = 0u; }
    if ((free_bytes == 0u) || (stack_wm_sp() <= bottom)) { g_stack_wm_overflow = 1u; }
    g_stack_wm_samples++;
}
