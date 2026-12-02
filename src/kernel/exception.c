/**
 * @file    exception.c
 * @brief   MOS RTOS 异常处理 — Data Abort / Prefetch Abort (v0.7 阶段12)
 *
 * 用户态访问非法地址有三种结局, 按"能不能补救"排序:
 *
 *   1. 缺页 / 写时复制 —— vm_fault 补好页表, 返回故障指令重放 (正常路径);
 *   2. 装了信号处理函数 —— 内核给它挂一条 SIGSEGV/SIGBUS, 把 si_addr
 *      填成故障地址, 返回 handler; handler 返回后指令重放, 如果地址
 *      还是错的会再次陷入 (和 POSIX 一致);
 *   3. 没装 handler / 信号被屏蔽 —— 按默认动作终止任务, 退出码 -信号号。
 *
 * 第 2 条是 v0.7 阶段12 新增的。在此之前所有"补不了"的故障都直接
 * task_exit(-11), 用户程序没有任何机会处理空指针、越界、写只读页这类
 * 可预期的错误。有了 si_addr, handler 才能知道是哪一次访问出的问题。
 *
 * 内核态自己触发的 Abort 仍然直接停机: 那说明内核有 bug, 继续跑只会
 * 反复异常。
 */

#include "kernel/task.h"
#include "lib/printf.h"
#include "mm/mmu.h"
#include "mm/vm.h"

/* =========================== CP15 故障寄存器 =========================== */

static inline u32 cp15_read_dfar(void)
{
    u32 val;
    __asm__ volatile ("MRC p15, 0, %0, c6, c0, 0" : "=r"(val));  /* DFAR */
    return val;
}

static inline u32 cp15_read_dfsr(void)
{
    u32 val;
    __asm__ volatile ("MRC p15, 0, %0, c5, c0, 0" : "=r"(val));  /* DFSR */
    return val;
}

static inline u32 cp15_read_ifar(void)
{
    u32 val;
    __asm__ volatile ("MRC p15, 0, %0, c6, c0, 2" : "=r"(val));  /* IFAR */
    return val;
}

static inline u32 cp15_read_ifsr(void)
{
    u32 val;
    __asm__ volatile ("MRC p15, 0, %0, c5, c0, 1" : "=r"(val));  /* IFSR */
    return val;
}

/* =========================== FSR 状态解码 =========================== */

/**
 * @brief  把 FSR[3:0] 的状态码翻译成可读字符串
 *
 * 常见值:
 *   0b00110  转换错误 (section) — 地址根本没映射
 *   0b01101  权限错误 (section) — 映射了但 AP 不允许 (我们的隔离就是这种)
 *   0b00001  对齐错误
 */
static const char *fsr_status_str(u32 fsr)
{
    switch (fsr & 0xFu) {
    case 0x1:  return "alignment fault";
    case 0x2:  return "debug event";
    case 0x3:  return "access flag fault (section)";
    case 0x5:  return "translation fault (section)";
    case 0x6:  return "translation fault (section)";
    case 0x7:  return "translation fault (page)";
    case 0x9:  return "domain fault (section)";
    case 0xB:  return "domain fault (page)";
    case 0xD:  return "permission fault (section)";
    case 0xF:  return "permission fault (page)";
    case 0x8:  return "synchronous external abort";
    case 0xE:  return "synchronous external abort (page)";
    default:   return "unknown";
    }
}

/* =========================== 公共处理 =========================== */

/**
 * @brief  打印故障现场的公共部分
 * @return 1 = 故障发生在用户态, 0 = 发生在内核态
 */
static int report_fault(const char *kind, u32 pc, u32 spsr,
                        u32 far, u32 fsr)
{
    task_t *cur = get_current();
    u32 mode = spsr & 0x1Fu;

    printf("\n========================================\n");
    printf("  [ABORT] %s\n", kind);
    printf("  task   : %s (pid=%u)\n",
           cur ? cur->name : "?", cur ? cur->pid : 0);
    printf("  mode   : %s (0x%X)\n",
           (mode == 0x10) ? "USR" : "SVC/kernel", mode);
    printf("  pc     : %X\n", pc);
    printf("  addr   : %X\n", far);
    printf("  fsr    : %X  (%s%s)\n", fsr,
           (fsr & (1u << 10)) ? "permission, " : "",
           fsr_status_str(fsr));
    printf("========================================\n");

    return (mode == 0x10) ? 1 : 0;
}

/* 故障状态码: 这些是"页没映射", 可以尝试按需补页 */
static int is_page_fault(u32 fsr)
{
    switch (fsr & 0xFu) {
    case 0x3:   /* access flag fault (section) */
    case 0x5:   /* translation fault (section): 1MB 没映射 */
    case 0x6:   /* translation fault (section) */
    case 0x7:   /* translation fault (page): 4KB 页没映射 ← 主要路径 */
        return 1;
    default:
        return 0;
    }
}

/**
 * @brief  写权限错误 (v0.6 阶段8 的写时复制路径)
 *
 * fork 之后父子共享的页是 AP=10 (用户只读), 任何一方写都会触发
 * permission fault (状态码 0xF 页 / 0xD section), 同时 WnR 位
 * (FSR bit11) = 1。这一类不是错误, 而是"该复制这一页了"的信号。
 */
static int is_write_perm_fault(u32 fsr)
{
    u32 status = fsr & 0xFu;

    if (status != 0xFu && status != 0xDu) {
        return 0;
    }
    return (fsr & (1u << 11)) ? 1 : 0;
}

/**
 * @brief  把 Data Abort 的 FSR 映射成 (信号号, si_code)
 *
 * 对齐错误按 POSIX 是 SIGBUS; 没映射是 SIGSEGV/SEGV_MAPERR;
 * 有映射但权限不对是 SIGSEGV/SEGV_ACCERR。外部总线错误归到 SIGBUS。
 */
static void data_fault_signal(u32 fsr, u32 *sig, u32 *code)
{
    switch (fsr & 0xFu) {
    case 0x1:
        *sig = SIGBUS;  *code = BUS_ADRALN;
        break;
    case 0x8:
    case 0xE:
        *sig = SIGBUS;  *code = BUS_ADRERR;
        break;
    case 0x5:
    case 0x6:
    case 0x7:
        *sig = SIGSEGV; *code = SEGV_MAPERR;
        break;
    default:
        *sig = SIGSEGV; *code = SEGV_ACCERR;
        break;
    }
}

/**
 * @brief  把一条故障信号交给当前任务, 返回用户态应该去哪里
 *
 * 先挂 pending, 再走统一的 user_signal_check:
 *   - 有 handler 且未被屏蔽 → 返回 handler 地址, 现场已经压进信号帧;
 *   - 没有 handler → user_signal_check 内部按默认动作 task_exit, 不返回;
 *   - 被屏蔽/SIG_IGN → pending 挂不进去, 继续重放只会无限 fault,
 *     这里按默认动作终止。
 *
 * @return 新的用户 PC (handler), 或者重放地址 (调用者继续处理)
 */
static u32 deliver_fault(u32 *frame, u32 fault_pc,
                         u32 sig, u32 code, u32 addr)
{
    u32 next;

    task_save_user_sp();

    if (task_signal_self(sig, 0, code, addr) != 0) {
        /* 挂不上 pending (不应发生: 故障信号不是实时信号) → 终止 */
        task_exit(-(s32)sig);
    }

    next = user_signal_check(frame, fault_pc);
    if (next == fault_pc) {
        /*
         * 信号被屏蔽或被 SIG_IGN 丢掉, 没有 handler 接手。
         * 返回故障指令只会再 fault 一次, 直接终止。
         */
        printf("[ABORT] %s: %s is blocked/ignored, terminating\n",
               get_current() ? get_current()->name : "?",
               (sig == SIGBUS) ? "SIGBUS" : "SIGSEGV");
        task_exit(-(s32)sig);
    }

    return next;
}

/**
 * @brief  Data Abort 处理 (startup.S 的 data_handler 调用)
 *
 * @param  frame     用户态 r0-r12 的保存区 (startup.S 压栈)
 * @param  fault_pc  触发故障的指令地址 (lr_abt - 8)
 * @param  spsr_abt  故障发生时的 CPSR (低 5 位 = 模式)
 * @return 应该返回的用户 PC: 补齐缺页时是 fault_pc (重放指令),
 *         投递信号时是 handler 地址。默认动作终止时不返回。
 */
u32 data_abort_handler(u32 *frame, u32 fault_pc, u32 spsr_abt)
{
    u32 dfsr = cp15_read_dfsr();
    u32 dfar = cp15_read_dfar();
    u32 mode = spsr_abt & 0x1Fu;

    /* ------------------- 内核态故障: 内核自己有 bug, 停机 ------------------- */
    if (mode != 0x10) {
        report_fault("Data Abort", fault_pc, spsr_abt, dfar, dfsr);
        printf("[ABORT] kernel fault — halting\n");
        while (1) {
            __asm__ volatile ("WFI");
        }
    }

    /* ------------------- 用户态: 缺页 / 写时复制 ------------------- */
    {
        int page_fault = is_page_fault(dfsr);
        int cow_fault  = (!page_fault && is_write_perm_fault(dfsr));
        int wr         = (dfsr & (1u << 11)) ? 1 : 0;

        if (page_fault || cow_fault) {
            /*
             * cow_fault 一定是写操作; 普通缺页按 FSR 的 WnR 位区分读写。
             */
            int rc = vm_fault(dfar, (u32)(cow_fault ? 1 : wr));

            if (rc == VM_OK) {
                /*
                 * 页表已经补好/复制好, TLB 里这一项也刷过了。
                 * 回到 fault_pc 重新执行同一条指令。
                 */
                return fault_pc;
            }

            /*
             * 补不了: 打出现场, 再补一句失败原因。
             * 这几类错误在调试时完全不同方向, 必须分开写:
             *   保护页 → 栈溢出, 去查递归/大局部变量;
             *   页框耗尽 → 内存不够, 去查泄漏或者调大池子;
             *   非法写 → 往代码区写, 或者地址越界。
             */
            report_fault("Data Abort", fault_pc, spsr_abt, dfar, dfsr);
            if (rc == VM_GUARD) {
                printf("[ABORT] stack overflow: %X is the guard page (%X)\n",
                       dfar, USER_GUARD_VADDR);
            } else if (rc == VM_NOMEM) {
                printf("[ABORT] out of page frames while faulting %X\n", dfar);
            } else {
                printf("[ABORT] %X is not a demand-paging address\n", dfar);
            }

            /*
             * 补不上的缺页是 MAPERR; 写只读页 (COW 失败) 是 ACCERR。
             * 栈保护页按 POSIX 也归 MAPERR (地址不可访问)。
             */
            return deliver_fault(frame, fault_pc, SIGSEGV,
                                 cow_fault ? SEGV_ACCERR : SEGV_MAPERR,
                                 dfar);
        }
    }

    /*
     * 不是缺页, 也不是 COW: 权限/对齐/总线错误。
     * 按 FSR 分类成 SIGSEGV 或 SIGBUS, si_addr 填故障地址。
     */
    report_fault("Data Abort", fault_pc, spsr_abt, dfar, dfsr);
    {
        u32 sig, code;
        data_fault_signal(dfsr, &sig, &code);
        return deliver_fault(frame, fault_pc, sig, code, dfar);
    }
}

/**
 * @brief  Prefetch Abort 处理 (取指失败: 跳到无权执行/未映射的地址)
 *
 * 阶段12 之后这里多了一种正常结局: 用户程序窗口 (0x09000000) 的
 * 代码页还没从文件装载。第一次执行到一个新页时, 取指就会 fault,
 * 这类 IFSR 状态同样是 translation fault, 交给 vm_fault 补页,
 * 返回 fault_pc 重新取这条指令。
 *
 * 其余情况 (往栈上跳、PC 越界、内核自己跑飞):
 *   - 用户态 → 投递 SIGSEGV (执行不可执行/未映射的地址, POSIX 也是
 *     SIGSEGV), si_addr = IFAR;
 *   - 内核态 → 停机。
 */
u32 prefetch_abort_handler(u32 *frame, u32 fault_pc, u32 spsr_abt)
{
    u32 ifsr = cp15_read_ifsr();
    u32 ifar = cp15_read_ifar();
    u32 mode = spsr_abt & 0x1Fu;

    if (mode != 0x10) {
        report_fault("Prefetch Abort", fault_pc, spsr_abt, ifar, ifsr);
        printf("[ABORT] kernel fault — halting\n");
        while (1) {
            __asm__ volatile ("WFI");
        }
    }

    if (is_page_fault(ifsr)) {
        int rc = vm_fault(ifar, 0);

        if (rc == VM_OK) {
            return fault_pc;        /* 代码页已装载, 重试取指 */
        }

        report_fault("Prefetch Abort", fault_pc, spsr_abt, ifar, ifsr);
        if (rc == VM_NOMEM) {
            printf("[ABORT] out of page frames while loading %X\n", ifar);
        } else {
            printf("[ABORT] %X is not a loadable program page\n", ifar);
        }

        return deliver_fault(frame, fault_pc,
                             SIGSEGV, SEGV_MAPERR, ifar);
    }

    report_fault("Prefetch Abort", fault_pc, spsr_abt, ifar, ifsr);
    return deliver_fault(frame, fault_pc, SIGSEGV, SEGV_ACCERR, ifar);
}
