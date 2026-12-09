/**
 * @file    task.c
 * @brief   MOS RTOS 任务管理与优先级抢占式调度器实现
 *
 * 这是整个 RTOS 的核心文件。包含:
 *   - 任务创建 / 栈初始化
 *   - 就绪队列 + 位图管理
 *   - O(1) 优先级调度 (CLZ 指令)
 *   - 上下文切换调度逻辑
 *   - 系统 tick 处理 (睡眠唤醒)
 */

#include "kernel/task.h"
#include "kernel/syscall.h"      /* EINVAL / ECHILD, task_wait 用 */
#include "lib/string.h"
#include "lib/printf.h"
#include "drivers/gic.h"        /* ENTER_CRITICAL / EXIT_CRITICAL */
#include "drivers/timer.h"
#include "drivers/uart.h"
#include "mm/slab.h"
#include "mm/mmu.h"
#include "mm/addr_space.h"
#include "lib/irq.h"

/* v0.6 阶段8: 汇编实现的 banked SP_usr 读写 + fork 返回跳板 */
extern u32  read_user_sp(void);
extern void write_user_sp(u32 sp);
extern u32  read_user_lr(void);
extern void write_user_lr(u32 lr);
extern void fork_return_trampoline(void);

/* =========================== 外部引用 =========================== */
/*
 * context_switch 是汇编实现的 (sched_asm.S)
 * 这里声明为 extern, 链接时汇编文件提供符号
 *
 * 调用约定:
 *   void context_switch(task_t *old, task_t *new);
 *   r0 = old (当前任务), r1 = new (下一个任务)
 */

/* =========================== 临界区宏 =========================== */
#define ENTER_CRITICAL()  __asm__ volatile("CPSID i" ::: "memory", "cc")
#define EXIT_CRITICAL()   __asm__ volatile("CPSIE i" ::: "memory", "cc")

/* 信号投递的内部实现, 定义在文件后半段; 调度器里也要用 */
static int sig_post_locked(task_t *t, u32 sig, u32 value, u32 sender,
                           u32 code, u32 addr);
static int sig_wake_locked(task_t *t, u32 sig);

/*
 * sched_asm.S 里 context_switch 用写死的偏移读写 old->sp / new->sp。
 * 往 task_t 中间插字段时必须同步改汇编, 这里用编译期断言兜底:
 * 偏移对不上直接编译失败, 而不是运行起来莫名其妙地卡死。
 */
typedef char task_sp_offset_check[
    (__builtin_offsetof(task_t, sp) == 56) ? 1 : -1];

/* =========================== 调度器全局变量 =========================== */

/** 32-bit 位图: bit31=prio0, bit0=prio31, 1 表示该优先级有待运行任务 */
static u32 ready_bitmap = 0;

/** 每级优先级的就绪循环链表头 */
static task_t *ready_queue[PRIO_COUNT];

/** 当前正在运行的任务 (全局 — sched_asm.S 需要引用) */
task_t *current_task = NULL;

/** 任务 ID 分配器 (递增) */
static u32 next_pid = 0;

/** 是否需要重新调度 (中断返回时检查) */
static volatile u32 need_resched = 0;

/**
 * 调度锁: >0 时 schedule() 直接返回。
 *
 * task_create_user 需要"分配地址空间 → 建 TCB → 填页表 → 伪造用户栈帧"
 * 这一串步骤全部完成后, 新任务才能被调度。但 task_create 内部会把任务
 * 挂进就绪队列并开中断, 这中间如果来一个 tick, 调度器就可能选中一个
 * 还没初始化完的任务。用调度锁把这段窗口盖住。
 */
static volatile u32 sched_lock = 0;

/** 调度流程重入保护: schedule() 执行期间不允许被中断里的 schedule() 打断 */
static volatile u32 sched_active = 0;

/** IDLE 任务 TCB (静态分配, 因为是最先创建的) */
static task_t idle_tcb;

/** TCB SLAB cache (task_init 中创建) */
static slab_cache_t *task_cache = NULL;

/** 全局 TCB 指针列表 + 计数 (供 sys_tick_handler 遍历唤醒) */
static task_t *tcb_list[32];  /* 动态增长上限 */
static u32 tcb_count = 0;

/* 延迟回收 (实现在本文件后半部分, schedule 里要提前调用) */
static void reclaim_drain(void);

/* 每任务 SP_usr / LR_usr 保存与恢复 (schedule 里使用) */
static void task_save_user_lr(task_t *t);
static void task_restore_user_sp(task_t *t);

/* v0.6 阶段10: 僵尸进程 / wait */
static task_t *find_task_by_pid(u32 pid);
static void task_unlink(task_t *t);
static void task_release_space(task_t *t);
static void task_free_zombie(task_t *t);

/* =========================== 任务栈池 =========================== */
/* 由 kernel.lds 提供的外部符号 */
extern u8 _task_stack_pool;
extern u8 _task_stack_pool_end;

/** 栈分配指针 (没有合适空闲块时从这里切) */
static u8 *stack_alloc_ptr = &_task_stack_pool;
static u32 stack_pool_remaining = 0;  /* 在 task_init 中计算 */

/* =========================== 内核栈空闲表 (v0.6 阶段5) =========================== */
/*
 * 任务退出后把栈还回来, 下次 task_create 优先复用。first fit,
 * 不做相邻块合并 —— 任务栈大小是 4KB 的整数倍, 反复申请/释放同样
 * 大小的块时 first fit 就够了, 碎片只在混用 4K/8K 时才会出现。
 */
#define STACK_FREE_MAX  16

typedef struct {
    u8 *base;
    u32 size;
} stack_block_t;

static stack_block_t stack_free_list[STACK_FREE_MAX];
static u32 stack_free_n = 0;

/* =========================== 延迟回收队列 (v0.6 阶段5) =========================== */
/*
 * 当前任务是在自己的内核栈上调用 task_kill / task_exit 的, TCB、
 * 内核栈、地址空间此刻都还在用。所以先挂进这个队列, 等调度挑中了
 * 别的任务 (running == 不是它) 再释放。
 */
#define RECLAIM_MAX     16

static task_t *reclaim_list[RECLAIM_MAX];
static u32 reclaim_n = 0;


/* =========================== 用户地址空间 (v0.6 阶段4) =========================== */
/*
 * 用户栈不再是内核地址空间里的一段共享内存, 而是每个任务私有的一张
 * 物理页, 映射到固定的虚拟地址 USER_STACK_VADDR。分配逻辑在
 * mm/addr_space.c, 这里只负责把结果填进 TCB。
 *
 * 内核态任务的栈仍然从上面的 .task_stacks 池分配。
 */

/* =========================== IDLE 任务 =========================== */

/**
 * @brief  IDLE 任务 — 没有其他就绪任务时运行
 *
 * 在 WFI (Wait For Interrupt) 指令上等待,
 * 任何中断都会唤醒 CPU 并检查是否需要调度。
 */
static void idle_entry(void)
{
    /*
     * IDLE 任务 — 没有其他就绪任务时运行
     * WFI: 使 CPU 进入低功耗等待状态,
     * 任何 IRQ/FIQ 都会唤醒 → 中断处理 → schedule()
     */
    while (1) {
        __asm__ volatile("WFI");
    }
    /* 如果 WFI 意外返回 (无中断唤醒), 循环继续 */
}

/* =========================== 栈管理 =========================== */

/**
 * @brief  从静态栈池分配一块栈
 * @param  size  栈大小 (字节)
 * @return 栈顶指针 (栈向下增长, 返回的是分配区域的顶端)
 *
 * v0.6 阶段5 起先查空闲表 (first fit), 找不到再从 bump 指针切。
 * 返回的是栈顶 (栈向下增长)。
 */
static u32 *stack_alloc(u32 size)
{
    u8 *stack;
    u32 i;

    size = (size + 7u) & ~7u;

    /* 1. 复用已经归还的块; 块比请求大就切掉前半部分 */
    for (i = 0; i < stack_free_n; i++) {
        if (stack_free_list[i].size >= size) {
            u8 *base = stack_free_list[i].base;

            stack_free_list[i].base += size;
            stack_free_list[i].size -= size;

            if (stack_free_list[i].size == 0) {
                stack_free_n--;
                stack_free_list[i] = stack_free_list[stack_free_n];
            }
            return (u32 *)(uintptr_t)(base + size);
        }
    }

    /* 2. 没有合适的空闲块 → 从 bump 指针切 */
    stack = stack_alloc_ptr;
    if (stack + size > &_task_stack_pool_end) {
        /* 栈池耗尽 — 这是严重错误 */
        return NULL;
    }

    stack_alloc_ptr += size;
    stack_pool_remaining -= size;
    return (u32 *)(uintptr_t)(stack + size);
}

/**
 * @brief  归还一块内核栈
 *
 * @param  top   栈顶 (stack_alloc 的返回值)
 * @param  size  栈大小
 *
 * 当前任务的栈不能马上还: task_kill 之后调用者还站在这块栈上。
 * 由延迟回收队列保证调用时序。
 */
static void stack_free(u8 *top, u32 size)
{
    u8 *base;
    u32 i;

    if (!top || size == 0) {
        return;
    }

    size = (size + 7u) & ~7u;
    base = top - size;

    /* 已经在空闲表里就不重复添加 (防御性检查) */
    for (i = 0; i < stack_free_n; i++) {
        if (stack_free_list[i].base == base &&
            stack_free_list[i].size == size) {
            return;
        }
    }

    if (stack_free_n < STACK_FREE_MAX) {
        stack_free_list[stack_free_n].base = base;
        stack_free_list[stack_free_n].size = size;
        stack_free_n++;
    }
}

/* =========================== 任务栈帧初始化 =========================== */

/**
 * @brief  初始化任务栈 — 伪造被 STMDB 保存过的上下文
 *
 * context_switch (sched_asm.S) 使用 STMDB/LDMIA:
 *   STMDB sp!, {r4-r11, lr}    → push 9 个寄存器, sp -= 36
 *   LDMIA sp!, {r4-r11, lr}    → pop 9 个寄存器, sp += 36
 *
 * STMDB 存储顺序 (内存低→高):
 *   [sp+0 ] = r4
 *   [sp+4 ] = r5
 *   ...
 *   [sp+28] = r11
 *   [sp+32] = lr
 *
 * context_switch 流程:
 *   保存: STMDB sp!, {r4-r11, lr}  → sp -= 36, 然后 STR sp → old->sp
 *   恢复: LDR sp ← new->sp, 然后 LDMIA sp!, {r4-r11, lr}  → sp += 36
 *   返回: BX lr
 *
 * 首次启动时 lr = entry, r4-r11 = 0, sp = 栈顶 - 36。
 *
 * @param  sp_top  栈顶指针 (stack_alloc 返回的)
 * @return 初始化后的 sp 值 (指向 r4 槽), 应存入 task->sp
 */
static u32 stack_init(u32 *sp_top, void (*entry)(void))
{
    /*
     * 从栈顶向下预留 9 个字 (36 字节) 给 r4-r11+lr
     * sp 指向 r4 槽 (最低地址)
     */
    u32 *sp = sp_top - 9;  /* 9 words: r4-r11(8) + lr(1) */

    sp[0] = 0;              /* r4  */
    sp[1] = 0;              /* r5  */
    sp[2] = 0;              /* r6  */
    sp[3] = 0;              /* r7  */
    sp[4] = 0;              /* r8  */
    sp[5] = 0;              /* r9  */
    sp[6] = 0;              /* r10 */
    sp[7] = 0;              /* r11 */
    sp[8] = (u32)entry;     /* lr → entry function */

    return (u32)sp;
}

/**
 * @brief  用户态任务首次进入的跳板 (汇编实现, sched_asm.S)
 *
 * 首次被调度到时, context_switch 会 BX 到它的地址。
 * 它负责: 设置用户栈 SP_usr, 然后通过异常返回切换到 USR 模式。
 */
extern void user_entry_trampoline(void);

/**
 * @brief  初始化用户态任务的内核栈帧
 *
 * 与 stack_init 的区别: lr 不再是入口函数, 而是 trampoline。
 * 入口函数和用户栈顶分别塞进 r4 / r5, 由 trampoline 读取。
 *
 * context_switch 恢复 {r4-r11, lr} 后 BX lr 跳到 trampoline:
 *   r4 = 用户入口, r5 = 用户栈顶, lr = trampoline
 *
 * @param  sp_top      内核栈顶
 * @param  entry       用户入口函数
 * @param  user_sp_top 用户栈顶
 * @return 初始化后的内核栈指针, 存入 task->sp
 */
static u32 stack_init_user(u32 *sp_top, void (*entry)(void), u32 *user_sp_top)
{
    u32 *sp = sp_top - 9;   /* 9 words: r4-r11(8) + lr(1) */

    sp[0] = (u32)(uintptr_t)entry;         /* r4 → 用户入口 */
    sp[1] = (u32)(uintptr_t)user_sp_top;   /* r5 → 用户栈顶 */
    sp[2] = 0;                              /* r6  */
    sp[3] = 0;                              /* r7  */
    sp[4] = 0;                              /* r8  */
    sp[5] = 0;                              /* r9  */
    sp[6] = 0;                              /* r10 */
    sp[7] = 0;                              /* r11 */
    sp[8] = (u32)(uintptr_t)user_entry_trampoline;  /* lr → trampoline */

    return (u32)sp;
}

/* =========================== 就绪队列操作 =========================== */

void ready_enqueue(task_t *t)
{
    u32 p = t->priority;

    t->state = TASK_READY;

    if (ready_queue[p] == NULL) {
        /* 该优先级首次有任务 → 环形单节点链表 */
        ready_queue[p] = t;
        t->next = t;
        t->prev = t;
    } else {
        /* 插入队尾 (环形双向链表) */
        task_t *head = ready_queue[p];
        task_t *tail = head->prev;

        t->next = head;
        t->prev = tail;
        tail->next = t;
        head->prev = t;
    }

    /* 设置位图中对应位 */
    ready_bitmap |= (1u << (31 - p));
}

void ready_dequeue(task_t *t)
{
    u32 p = t->priority;

    if (t->next == t) {
        /* 该优先级只有一个任务 */
        ready_queue[p] = NULL;
    } else {
        /* 从环形链表中移除 */
        t->prev->next = t->next;
        t->next->prev = t->prev;

        if (ready_queue[p] == t) {
            ready_queue[p] = t->next;
        }
    }

    t->next = NULL;
    t->prev = NULL;

    /* 如果该优先级队列为空, 清除位图位 */
    if (ready_queue[p] == NULL) {
        ready_bitmap &= ~(1u << (31 - p));
    }
}

/* =========================== 调度器核心 =========================== */

task_t *pick_next_task(void)
{
    if (ready_bitmap == 0) {
        /* 没有就绪任务 (异常情况) → 返回 IDLE */
        return &idle_tcb;
    }

    /* __builtin_clz: 计算前导零个数
     * ready_bitmap 中 bit31=prio0, bit0=prio31
     *
     * 示例:
     *   ready_bitmap = 0x80000000  → CLZ = 0  → prio=0 有任务
     *   ready_bitmap = 0x00008000  → CLZ = 16 → prio=16 有任务
     *   ready_bitmap = 0x00000001  → CLZ = 31 → prio=31 有任务 (IDLE)
     */
    int highest = __builtin_clz(ready_bitmap);

    /* 返回该优先级链表的第一个 (环形链表的头) */
    return ready_queue[highest];
}

void schedule(void)
{
    task_t *next;

    /*
     * 调度器还没启动 (current_task == NULL) 时不调度。
     *
     * 这个保护很关键: sched_start 之前 timer 中断也会进来,
     * 此时任务可能还没创建完 (task_create 尚未 return),
     * 如果这里直接 context_switch(NULL, next) 就会"提前启动"新任务,
     * 把 task_create 的剩余流程 (含 task_create_user 的 stack_init_user)
     * 整个跳过, 导致用户栈没建、trampoline 没生效。
     */
    if (current_task == NULL) {
        return;
    }

    /* 有任务正在初始化 → 先不切, 免得跑到半成品上 */
    if (sched_lock != 0) {
        return;
    }

    /*
     * 不允许嵌套调度。
     *
     * schedule() 这一段跑在"当前任务"的栈上。如果里面开中断时来了
     * 一个 tick, 中断里的 schedule() 会在这里再切一次, 把外层这次
     * 调度整个丢掉 —— 外层的 current_task 已经改过了, 后面的回收
     * 代码再也不会执行。
     *
     * 症状很隐蔽: 任务退出时地址空间偶尔回收不回来 (6 个任务只收回
     * 5 个), 而且每次跑的结果都不一样。
     *
     * 中断想调度的话, 把 need_resched 留着, 等这次切完自然会处理。
     */
    if (sched_active) {
        return;
    }
    sched_active = 1;

    /*
     * 退出中的任务在这里才变成真正的僵尸 (v0.6 阶段10)。
     *
     * task_exit 只标 TASK_EXITING: 那时候它还站在自己的内核栈上,
     * 后面还有代码要跑。到了这一步, 马上就是 context_switch,
     * 并且 sched_active 挡着所有重入, 父进程不可能提前回收它。
     * 把唤醒父进程也放在这里, 父进程被选中之后才第一次看到
     * 这个僵尸。
     */
    if (current_task->state == TASK_EXITING) {
        task_t *parent = NULL;

        if (current_task->forked_from != 0) {
            parent = find_task_by_pid(current_task->forked_from);
        }

        current_task->state = TASK_ZOMBIE;

        /*
         * v0.7 阶段9: 子进程退出时给父进程挂一个 SIGCHLD。
         *
         * 这里已经在调度器里、紧挨着 context_switch, 不能走
         * task_signal_send_info 的唤醒/抢占路径 (那会递归进
         * schedule), 所以只挂 pending, 唤醒由下面两段自己处理。
         * SIGCHLD 携带的值就是子进程的退出码, si_pid 是子进程。
         */
        if (parent && parent != current_task) {
            sig_post_locked(parent, SIGCHLD, (u32)current_task->exit_code,
                            current_task->pid, SI_CHLD, 0);
        }

        if (parent && parent->wait_active && parent->state == TASK_BLOCKED &&
            (parent->wait_pid == 0 || parent->wait_pid == current_task->pid)) {
            parent->wait_active = 0;
            ready_enqueue(parent);
        } else if (parent && parent->sig_suspended &&
                   parent->state == TASK_BLOCKED &&
                   !(parent->sig_blocked & (1u << SIGCHLD)) &&
                   !(parent->sig_ignore & (1u << SIGCHLD))) {
            /*
             * 父进程正卡在 sigsuspend 里等子进程: 这是一条能送达的
             * 信号, 把它放回就绪队列, sigsuspend 会按 -EINTR 返回。
             * 被忽略的 SIGCHLD 不唤醒 —— SIG_IGN 的信号不该产生任何
             * 可见效果。
             */
            parent->sig_suspended = 0;
            ready_enqueue(parent);
        }
    }

    /*
     * 回收上一轮被杀掉的任务。
     * 这里已经不在它们的栈上了 (current_task 不是它们), 所以
     * 地址空间、内核栈、TCB 可以一起还回去。
     */
    reclaim_drain();

    next = pick_next_task();

    if (next != current_task) {
        task_t *old = current_task;

        current_task = next;
        next->state = TASK_RUNNING;

        /*
         * 保存当前任务的 LR_usr, 再恢复新任务的 SP_usr / LR_usr。
         *
         * 两个都是 banked 寄存器, 不随 TCB 自动切换。v0.7 阶段3 之前
         * 只处理了 SP: 信号投递把 LR_usr 改成 tramp 之后, handler 如果
         * 被 tick 切走, 别的用户任务会把 LR_usr 覆盖, handler 返回时
         * 就跳到别人的返回地址上。
         */
        task_save_user_lr(old);
        task_restore_user_sp(next);

        /*
         * 换地址空间 (v0.6 阶段4/5)。
         * 必须在 context_switch 之前: 新任务的内核栈和 TCB 都在内核区,
         * 每张页表里映射一致, 所以换表过程中当前指令和栈都还有效。
         *
         * 阶段5 带 ASID: 只写 TTBR0, 不刷 TLB。
         */
        mmu_activate(next->l1_phys, next->asid);

        /* 切换前解除, 新任务看到的应该是可以正常调度的状态 */
        sched_active = 0;
        context_switch(old, next);
    } else {
        sched_active = 0;
    }
}

void sched_start(void)
{
    /*
     * 启动第一个任务:
     *   取最高优先级就绪任务, 直接 context_switch(NULL, first)。
     *   context_switch 检测到 old==NULL 时只恢复不保存。
     */
    task_t *first = pick_next_task();

    if (!first) {
        first = &idle_tcb;
    }

    current_task = first;
    first->state = TASK_RUNNING;

    task_restore_user_sp(first);
    mmu_activate(first->l1_phys, first->asid);
    context_switch(NULL, first);

    /* 不会到达这里 */
}

task_t *get_current(void)
{
    return current_task;
}

/* =========================== 任务控制 =========================== */

void task_yield(void)
{
    ENTER_CRITICAL();

    /*
     * MOS 模型: RUNNING 任务也在就绪队列里。
     * 所以必须先 dequeue 再 enqueue, 把当前任务移到队尾,
     * 否则会重复插入导致环形链表损坏 (当前任务自环)。
     */
    ready_dequeue(current_task);
    ready_enqueue(current_task);

    EXIT_CRITICAL();
    schedule();
}

void task_change_priority(task_t *t, u32 new_priority)
{
    if (!t) return;
    if (t->priority == new_priority) return;

    /*
     * 如果任务在就绪队列中 → 从旧优先级移出, 放入新优先级。
     * RUNNING 任务也在就绪队列中 (MOS 设计), 所以统一处理。
     * BLOCKED/SLEEPING 任务不在就绪队列 → 只改字段。
     */
    if (t->state == TASK_READY || t->state == TASK_RUNNING) {
        ready_dequeue(t);
        t->priority = new_priority;
        ready_enqueue(t);
    } else {
        t->priority = new_priority;
    }
}

void sched_request(void)
{
    need_resched = 1;
}

s32 task_sleep(u32 ms)
{
    if (ms == 0) return 0;

    ENTER_CRITICAL();

    /*
     * v0.7 阶段3: 睡眠之前检查可投递信号。信号在系统调用入口之前
     * 就到了的话, 直接返回 -EINTR, 否则会睡到超时才被投递。
     */
    if (current_task->sig_pending & ~current_task->sig_blocked & 0xFFFFFFFEu) {
        EXIT_CRITICAL();
        return -EINTR;
    }

    current_task->sleep_ticks = ms / TICK_MS;
    if (current_task->sleep_ticks == 0) {
        current_task->sleep_ticks = 1;  /* 至少睡 1 tick */
    }
    current_task->state = TASK_SLEEPING;

    /* 关键: 从就绪队列移除, 否则 pick_next_task 会再次选中自己 */
    ready_dequeue(current_task);

    EXIT_CRITICAL();
    schedule();

    /*
     * v0.7 阶段3: 正常睡醒由 sys_tick_handler 唤醒; 信号打断由
     * task_signal_send 唤醒并置 sig_interrupted, 这里按 -EINTR 返回。
     */
    if (current_task->sig_interrupted) {
        current_task->sig_interrupted = 0;
        return -EINTR;
    }
    return 0;
}

/* =========================== 系统 tick =========================== */

/*
 * 遍历所有 TCB, 递减睡眠任务的 sleep_ticks。
 * v0.1 任务数少 (< 16), O(n) 遍历即可。
 * 后续 v0.2 可优化为单独的睡眠链表。
 */
void sys_tick_handler(void)
{
    u32 i;
    u32 now = timer_get_ticks();

    for (i = 0; i < tcb_count; i++) {
        task_t *t = tcb_list[i];

        if (!t) {
            continue;
        }

        if (t->state == TASK_SLEEPING) {
            if (t->sleep_ticks > 0) {
                t->sleep_ticks--;
                if (t->sleep_ticks == 0) {
                    /* 睡够了 → 放回就绪队列 */
                    t->state = TASK_READY;
                    ready_enqueue(t);
                    need_resched = 1;
                }
            }
        }

        /*
         * v0.7 阶段11: alarm / setitimer 到期。
         *
         * 到期投递 SIGALRM 并唤醒睡眠/阻塞/挂起的任务 —— 这正是
         * alarm 能打断 sleep 的原因。SIG_IGN 的连 pending 都不置,
         * 也不唤醒; 被屏蔽的留在 pending 里, 等解除屏蔽再投递。
         *
         * 重复定时器直接按 "现在 + interval" 重装, 而不是累加,
         * 避免任务被抢占一段时间后补发一串已经过期的信号。
         */
        if (t->alarm_tick != 0 && (s32)(now - t->alarm_tick) >= 0) {
            if (t->alarm_interval != 0) {
                t->alarm_tick = now + t->alarm_interval;
            } else {
                t->alarm_tick = 0;
            }

            if (t->is_user && !(t->sig_ignore & (1u << SIGALRM))) {
                if (sig_post_locked(t, SIGALRM, 0, 0, SI_ALRM, 0) == 0) {
                    sig_wake_locked(t, SIGALRM);
                }
            }
        }
    }
}

/* =========================== alarm / setitimer (v0.7 阶段11) =========================== */

s32 task_alarm(u32 seconds)
{
    task_t *t = current_task;
    u32 now;
    s32 remaining = 0;

    if (!t) {
        return -ESRCH;
    }

    /* 防止 seconds * 1000 在 u32 里溢出; 一天已经远超演示需要 */
    if (seconds > 86400u) {
        seconds = 86400u;
    }

    ENTER_CRITICAL();

    now = timer_get_ticks();

    /*
     * 返回值是"上一个 alarm 还剩几秒" (POSIX 语义, 向上取整)。
     * 已经到期的 alarm 算 0。
     */
    if (t->alarm_tick != 0) {
        s32 left = (s32)(t->alarm_tick - now);
        if (left > 0) {
            remaining = (left + (s32)(1000u / TICK_MS) - 1) /
                        (s32)(1000u / TICK_MS);
        }
    }

    t->alarm_interval = 0;
    if (seconds != 0) {
        t->alarm_tick = now + seconds * (1000u / TICK_MS);
    } else {
        t->alarm_tick = 0;
    }

    EXIT_CRITICAL();
    return remaining;
}

s32 task_setitimer(u32 initial_ms, u32 interval_ms)
{
    task_t *t = current_task;
    u32 now;
    u32 initial_ticks;
    u32 interval_ticks;

    if (!t) {
        return -ESRCH;
    }

    /* 上限一天, 避免在 u32 里绕回去 */
    if (initial_ms > 86400000u)  initial_ms  = 86400000u;
    if (interval_ms > 86400000u) interval_ms = 86400000u;

    initial_ticks  = initial_ms / TICK_MS;
    interval_ticks = interval_ms / TICK_MS;
    if (initial_ms != 0 && initial_ticks == 0)  initial_ticks = 1;
    if (interval_ms != 0 && interval_ticks == 0) interval_ticks = 1;

    ENTER_CRITICAL();

    now = timer_get_ticks();
    t->alarm_interval = interval_ticks;
    t->alarm_tick = (initial_ticks != 0) ? (now + initial_ticks) : 0;

    EXIT_CRITICAL();
    return 0;
}

/* =========================== 任务子系统初始化 =========================== */

void task_init(void)
{
    int i;

    /* 初始化就绪队列 */
    ready_bitmap = 0;
    for (i = 0; i < PRIO_COUNT; i++) {
        ready_queue[i] = NULL;
    }

    /* 初始化栈池 */
    stack_pool_remaining = (u32)(&_task_stack_pool_end - &_task_stack_pool);
    stack_alloc_ptr = &_task_stack_pool;

    current_task = NULL;
    next_pid = 0;
    need_resched = 0;

    /* 创建 IDLE 任务 */
    idle_tcb.pid         = next_pid++;
    idle_tcb.priority    = PRIO_IDLE;
    idle_tcb.state       = TASK_READY;
    idle_tcb.sleep_ticks = 0;
    idle_tcb.sp          = 0;
    idle_tcb.stack_base  = NULL;
    idle_tcb.stack_size  = 0;
    idle_tcb.entry       = idle_entry;
    idle_tcb.arg         = NULL;
    idle_tcb.next        = NULL;
    idle_tcb.prev        = NULL;
    idle_tcb.block_obj   = NULL;
    idle_tcb.original_priority = PRIO_IDLE;
    idle_tcb.held_mutex  = NULL;
    idle_tcb.is_user     = 0;
    idle_tcb.user_sp     = 0;
    idle_tcb.l1_phys     = mmu_kernel_l1();
    idle_tcb.l2_phys     = 0;
    idle_tcb.l2_code_phys = 0;
    idle_tcb.pf_count    = 0;
    idle_tcb.forked_from = 0;
    idle_tcb.exit_code   = 0;
    idle_tcb.wait_pid    = 0;
    idle_tcb.wait_active = 0;

    /* IDLE 使用自己的静态栈 (512B, 8 字节对齐) */
    static u8 idle_stack[512] __attribute__((aligned(8)));
    idle_tcb.stack_base = (u32 *)(uintptr_t)idle_stack;
    idle_tcb.stack_size = sizeof(idle_stack);
    /* 用 stack_init 创建正确的上下文帧, 避免 LDMIA 加载到垃圾值 */
    {
        u32 *sp_top = (u32 *)(uintptr_t)(idle_stack + sizeof(idle_stack));
        idle_tcb.sp = stack_init(sp_top, idle_entry);
    }

    /* 注册 IDLE 到全局 TCB 列表 */
    tcb_list[0] = &idle_tcb;
    tcb_count = 1;

    /* IDLE 入就绪队列 */
    idle_tcb.state = TASK_READY;
    ready_enqueue(&idle_tcb);

    /*
     * IDLE 任务的名称
     * 使用 memcpy 避免 strcpy (这里简单处理)
     */
    const char *idle_name = "idle";
    for (i = 0; i < TASK_NAME_MAX - 1 && idle_name[i]; i++) {
        idle_tcb.name[i] = idle_name[i];
    }
    idle_tcb.name[i] = '\0';

    /* 创建 TCB SLAB cache — 替代原来的 tcb_pool[16] 静态数组 */
    task_cache = slab_create("task_t", sizeof(task_t));
}

task_t *task_create(void (*entry)(void), const char *name,
                    u32 priority, u32 stack_size)
{
    task_t *t;
    int i;

    if (!entry) return NULL;
    if (priority >= PRIO_COUNT) return NULL;

    /* 1. 分配栈 */
    u32 *stack = stack_alloc(stack_size);
    if (!stack) return NULL;

    /* 栈向下增长, stack 指向分配区域的顶, 8 字节对齐 */
    u32 *sp_top = (u32 *)(((u32)(uintptr_t)stack) & ~0x7u);

    /* 2. 初始化栈帧 */
    u32 init_sp = stack_init(sp_top, entry);

    /* 3. 分配 TCB (v0.4: SLAB 动态分配, 不再有 16 个的静态限制) */
    if (tcb_count >= 32) return NULL;  /* tcb_list 指针数组上限 */
    t = (task_t *)slab_alloc(task_cache);
    if (!t) return NULL;               /* SLAB 内存不足 */

    /* SLAB 复用已释放的内存, 需要清零 (next/prev/block_obj/held_mutex 等) */
    for (i = 0; i < (int)(sizeof(task_t) / 4); i++) {
        ((u32 *)t)[i] = 0;
    }

    tcb_list[tcb_count] = t;
    tcb_count++;

    /* 4. 填充 TCB */
    t->pid         = next_pid++;
    t->pgid        = t->pid;    /* v0.7 阶段14: 新任务自成一个进程组 */
    t->sid         = t->pid;    /* v0.7 阶段16: 同时是会话首进程 */
    t->priority    = priority;
    t->state       = TASK_READY;
    t->sleep_ticks = 0;
    t->sp          = init_sp;
    t->stack_base  = (u32 *)stack;
    t->stack_size  = stack_size;
    t->entry       = entry;
    t->arg         = NULL;
    t->next        = NULL;
    t->prev        = NULL;
    t->block_obj   = NULL;
    t->original_priority = priority;
    t->held_mutex  = NULL;
    t->is_user     = 0;
    t->user_sp     = 0;

    /* v0.6 阶段4/5: 内核态任务使用内核主页表 (ASID 0), 没有私有地址空间 */
    t->l1_phys     = mmu_kernel_l1();
    t->l2_phys     = 0;
    t->l2_code_phys = 0;
    t->pf_count    = 0;
    t->asid        = 0;
    t->as_slot     = 0;
    t->as_valid    = 0;

    /* v0.5: 初始化文件描述符表 */
    {
        u32 fi;
        for (fi = 0; fi < MAX_FD_PER_TASK; fi++) {
            t->fd_table[fi].in_use    = 0;
            t->fd_table[fi].inode_num = 0;
            t->fd_table[fi].of_idx    = 0;
            t->fd_table[fi].offset    = 0;
            t->fd_table[fi].flags     = 0;
        }
    }

    /* 填充名称 */
    for (i = 0; i < TASK_NAME_MAX - 1 && name && name[i]; i++) {
        t->name[i] = name[i];
    }
    t->name[i] = '\0';

    /* 5. 加入就绪队列 */
    ENTER_CRITICAL();
    ready_enqueue(t);

    /* 6. 如果新任务优先级更高 → 标记需要调度 */
    if (current_task && priority < current_task->priority) {
        need_resched = 1;
    }
    EXIT_CRITICAL();

    return t;
}

/* =========================== 用户态任务 (v0.6 阶段2) =========================== */

task_t *task_create_user(void (*entry)(void), const char *name,
                         u32 priority, u32 kstack_size, u32 ustack_size)
{
    task_t *t;
    user_space_t as;
    u32 *kstack_top;

    if (!entry) return NULL;

    sched_lock++;               /* 初始化完成前不允许调度 */

    /* 1. 分配独立地址空间 (L1/L2 页表 + 数据页 + 64KB 栈) */
    if (user_space_create(&as) != 0) {
        sched_lock--;
        return NULL;
    }

    /* 2. 复用 task_create 分配内核栈 + TCB 并挂进就绪队列。
     *    它伪造的是"内核态入口"帧, 下面会覆盖成用户态跳板帧。 */
    t = task_create(entry, name, priority, kstack_size);
    if (!t) {
        /* TCB/内核栈没拿到, 地址空间要还回去 */
        user_space_destroy(&as);
        sched_lock--;
        return NULL;
    }

    /*
     * 3. 绑定地址空间。
     *    阶段6 之后栈上限是虚拟地址决定的 (0x08102000 - 0x081FFFFF,
     *    最多 1016KB), 物理页在访问时才分配。ustack_size 参数保留
     *    是为了接口稳定, 目前不参与映射。
     */
    (void)ustack_size;

    t->l1_phys    = as.l1_phys;
    t->l2_phys    = as.l2_phys;
    t->l2_code_phys = as.l2_code_phys;
    t->pf_count   = 0;
    t->asid       = as.asid;
    t->as_slot    = as.slot;
    t->as_valid   = 1;
    t->user_sp    = USER_STACK_TOP;
    t->is_user    = 1;
    t->prog_valid = 0;
    t->elf_loads  = 0;

    /* 4. 重新伪造内核栈帧: 首次调度时经 trampoline 切到用户态。
     *    用户栈顶用固定虚拟地址, 物理页由本任务的页表决定。 */
    kstack_top = (u32 *)(((u32)(uintptr_t)t->stack_base) & ~0x7u);
    t->sp = stack_init_user(kstack_top, entry, (u32 *)(uintptr_t)USER_STACK_TOP);

    /* 5. 解除调度锁, 此时任务已经完整, 可以安全调度 */
    sched_lock--;
    if (sched_lock == 0 && need_resched) {
        schedule();
    }

    return t;
}

/* =========================== fork / COW (v0.6 阶段8) =========================== */

/*
 * v0.7 阶段15: SP_usr 当前属于哪个任务。
 *
 * schedule() 里 current_task 先改成 next, 之后才把 next 的 SP 写进
 * SP_usr。这中间开着一小段中断窗口: 如果 tick 正好进来, 它会把
 * 上一个任务残留的 SP 存进 next 的 TCB, 下一次切回 next 时用户栈
 * 就整体偏移了。这里记一下 SP_usr 的归属, 只允许"自己存自己的",
 * 窗口期内的保存直接跳过 —— 上一个任务的 SP 在它进内核时已经存过。
 */
static task_t *user_sp_owner;

void task_save_user_sp(void)
{
    task_t *t = current_task;

    if (t && t->is_user && user_sp_owner == t) {
        t->user_sp = read_user_sp();
    }
}

/**
 * @brief  切换到用户任务之前, 把它的 SP_usr 写回 banked 寄存器
 *
 * SP_usr 是 CPU 全局的, 不跟着 TCB 走。切换时必须显式恢复, 否则
 * 一个任务会踩到上一个任务的用户栈。写 SP_usr 要借道 SYS 模式,
 * 中间不能被中断打断, 所以关一下中断 (调用者可能开着中断)。
 */
static void task_restore_user_sp(task_t *t)
{
    u32 cpsr;

    if (!t || !t->is_user) {
        return;
    }

    cpsr = irq_save();
    write_user_sp(t->user_sp);
    write_user_lr(t->user_lr);
    user_sp_owner = t;                  /* SP_usr 现在归 t */
    irq_restore(cpsr);
}

/**
 * @brief  把当前任务的 LR_usr 存回 TCB (v0.7 阶段3)
 *
 * LR_usr 是 CPU 全局的 banked 寄存器, 和 SP_usr 一样不跟 TCB 走。
 * 信号投递会把 LR_usr 改成 tramp; 如果 handler 被时钟中断切走,
 * 下一个用户任务会用 LR_usr 做函数返回, 再切回来时 handler 的
 * 返回地址就变成了别人的值, 直接跑飞。
 *
 * 在每次 context_switch 之前调用 (当前任务还是 old)。
 */
static void task_save_user_lr(task_t *t)
{
    u32 cpsr;

    if (!t || !t->is_user) {
        return;
    }

    cpsr = irq_save();
    t->user_lr = read_user_lr();
    irq_restore(cpsr);
}

/*
 * fork 子进程第一次返回用户态前的准备 (sched_asm.S 的跳板调用)。
 *
 * 用户栈顶和返回 PC 都从 TCB 读, 不再用 r4/r5 当载体 —— r4-r11 是
 * AAPCS 的 callee-saved 寄存器, 父进程的函数可能正把活值放在里面
 * (v0.7 阶段8 就踩到了: u_signal 把 sig_tramp 地址留在 r5, 子进程
 * fork 之后拿到的却是返回 PC)。
 *
 * 这个函数在 SVC 模式跑, 只改 SP_usr 和返回值, 不碰 r4-r11。
 */
u32 fork_child_setup(void)
{
    task_t *t = get_current();

    if (!t || !t->is_user) {
        return 0;
    }

    write_user_sp(t->user_sp);
    return (u32)(uintptr_t)t->entry;
}

task_t *task_fork(task_t *parent, u32 user_pc, const u32 *parent_frame)
{
    task_t *child;
    user_space_t parent_as;
    user_space_t as;
    u32 *sp;
    u32 *kstack_top;
    u32 i;

    if (!parent || !parent->is_user || parent->l2_phys == 0) {
        return NULL;
    }

    sched_lock++;               /* 子任务完整之前不允许调度 */

    /* 1. 复制地址空间: 已映射页共享并改成只读, swap 页复制槽 */
    parent_as.l1_phys = parent->l1_phys;
    parent_as.l2_phys = parent->l2_phys;
    parent_as.l2_code_phys = parent->l2_code_phys;
    parent_as.asid    = parent->asid;
    parent_as.slot    = parent->as_slot;

    if (user_space_fork(&as, &parent_as) != 0) {
        sched_lock--;
        return NULL;
    }

    /* 2. 复用 task_create 分配内核栈 + TCB (它会自动挂进就绪队列) */
    child = task_create(parent->entry, "fork_child",
                        parent->priority, STACK_4K);
    if (!child) {
        user_space_destroy(&as);
        sched_lock--;
        return NULL;
    }

    /*
     * 3. 覆盖 task_create 伪造的"首次执行 entry"上下文帧, 换成
     *    返回用户态的 fork 跳板帧:
     *
     *      sp[0..7] = r4-r11, 取父进程进 SVC 时的现场
     *      sp[8]    = lr = fork_return_trampoline
     *
     *    r4-r11 是 callee-saved 寄存器, 父进程调用 fork 的函数可能正
     *    拿它们存着活值。子进程必须原样继承, 否则从 fork 返回之后
     *    一用就是错的。用户栈顶和返回 PC 改由跳板从 TCB 读
     *    (fork_child_setup), 不再占用 r4/r5。
     *
     *    context_switch 恢复这 9 个字后 BX 到跳板, 跳板设置
     *    SP_usr / SPSR 并异常返回用户态。
     */
    kstack_top = (u32 *)(((u32)(uintptr_t)child->stack_base) & ~0x7u);
    sp = kstack_top - 9;
    for (i = 0; i < 8; i++) {
        sp[i] = parent_frame ? parent_frame[4 + i] : 0;   /* r4-r11 */
    }
    sp[8] = (u32)(uintptr_t)fork_return_trampoline;
    child->sp = (u32)(uintptr_t)sp;
    child->entry = (void (*)(void))(uintptr_t)user_pc;    /* 跳板从这里取 */

    /* 4. 绑定新的地址空间和用户态状态 */
    child->is_user  = 1;
    child->user_sp  = parent->user_sp;
    child->l1_phys  = as.l1_phys;
    child->l2_phys  = as.l2_phys;
    child->l2_code_phys = as.l2_code_phys;
    child->asid     = as.asid;
    child->as_slot  = as.slot;
    child->as_valid = 1;
    child->pf_count = 0;
    child->cow_count    = 0;
    child->forked_from  = parent->pid;
    child->pgid         = parent->pgid;     /* v0.7 阶段14: 继承进程组 */
    child->sid          = parent->sid;      /* v0.7 阶段16: 继承会话 */
    child->vm_clock = 0;
    child->swap_out = 0;
    child->swap_in  = 0;

    /*
     * 程序映像按值复制: 子进程继承父进程的程序。已经装载过的页在
     * user_space_fork 里已经复制成独立帧; 还没装载的页保留 fault,
     * 子进程第一次访问时按同一份路径/段表自己读文件。
     */
    child->prog = parent->prog;
    child->prog_valid = parent->prog_valid;
    child->elf_loads  = 0;

    /* v0.7 阶段2: 子进程继承信号处理函数, 但 pending 位清空 ——
     * 父进程还没处理的信号不该突然打到刚 fork 出来的孩子身上。 */
    for (i = 0; i < MOS_NSIG; i++) {
        child->sig_handler[i] = parent->sig_handler[i];
        child->sig_tramp[i]   = parent->sig_tramp[i];
        child->sig_flags[i]   = parent->sig_flags[i];   /* 处置方式继承 */
        child->sig_mask[i]    = parent->sig_mask[i];
        child->sig_count[i]   = 0;                  /* 排队份数不继承 */
        child->sig_value[i]   = 0;                  /* 待投递的值也不继承 */
        child->sig_sender[i]  = 0;                  /* 阶段8: 发送方同样不继承 */
        child->sig_code[i]    = SI_USER;
        child->sig_addr[i]    = 0;                  /* 阶段12: 故障地址不继承 */
    }
    for (i = 0; i < MOS_RT_SIGS; i++) {
        u32 k;

        child->sig_rt_head[i] = 0;
        for (k = 0; k < MOS_SIG_MAXPENDING; k++) {
            child->sig_rt_sender[i][k] = 0;
            child->sig_rt_code[i][k]   = SI_USER;
            child->sig_rt_addr[i][k]   = 0;
        }
    }
    child->sig_pending     = 0;
    child->sig_ignore      = parent->sig_ignore;    /* SIG_IGN 是处置方式, 继承 */
    child->sig_blocked     = parent->sig_blocked;   /* fork 继承屏蔽字 */
    child->sig_interrupted = 0;
    child->block_remove    = NULL;

    child->block_obj = NULL;
    child->held_mutex = NULL;
    child->sleep_ticks = 0;
    /* v0.7 阶段11: alarm 不跨 fork 继承 (POSIX) */
    child->alarm_tick = 0;
    child->alarm_interval = 0;
    child->original_priority = parent->priority;

    /* 文件描述符表按值复制 (演示版: 不做到"共享文件偏移") */
    for (i = 0; i < MAX_FD_PER_TASK; i++) {
        child->fd_table[i] = parent->fd_table[i];
    }

    /* 名字加 _c 后缀, 日志里能分出父子 */
    for (i = 0; i < TASK_NAME_MAX - 3 && parent->name[i]; i++) {
        child->name[i] = parent->name[i];
    }
    child->name[i++] = '_';
    child->name[i++] = 'c';
    child->name[i]   = '\0';

    printf("[FORK] %s(pid %u) -> %s(pid %u), pc=%X sp=%X\n",
           parent->name, parent->pid, child->name, child->pid,
           user_pc, parent->user_sp);

    sched_lock--;
    if (sched_lock == 0 && need_resched) {
        schedule();
    }

    return child;
}

/* =========================== 任务终止 (v0.6 阶段3) =========================== */

/**
 * @brief  杀死指定任务 (被 exception.c / task_exit 的孤儿路径调用)
 *
 * "杀死"在这里的意思是把任务从所有调度结构里摘掉:
 *   1. 从就绪队列移除 (RUNNING 任务也在队列里, 这是 MOS 的设计)
 *   2. 状态置 TASK_DEAD
 *   3. 从全局 TCB 列表移除, 避免 sys_tick_handler 再访问它
 *
 * 不释放 TCB 和内核栈: 被杀死任务的栈上此刻还躺着调用者的现场
 * (系统调用/异常处理帧), 必须等调度切走之后才能回收。自己杀自己
 * 时挂进延迟回收队列, 由下一次 schedule() 里的 reclaim_drain 处理。
 */
/**
 * @brief  释放任务占用的用户地址空间 (页表槽位 + 页框 + swap 槽)
 *
 * 单独抽出来是因为僵尸进程只需要还地址空间: TCB 和内核栈要留给
 * 父进程 wait 时取退出码, 取完才能释放。
 *
 * 释放过程要开关中断、还要刷 TLB, 中途被打断是正常的。如果
 * 读完 as_valid 才去做释放, 中间任何一次重入都会看到"还有
 * 地址空间", 同一份槽位就被释放两次。这里先原子地清零,
 * 谁读到 0 谁就不管。
 */
static void task_release_space(task_t *t)
{
    user_space_t us;
    u32 valid;

    if (!t || t == &idle_tcb) {
        return;
    }

    ENTER_CRITICAL();
    valid = t->as_valid;
    t->as_valid = 0;
    us.l1_phys    = t->l1_phys;
    us.l2_phys    = t->l2_phys;
    us.l2_code_phys = t->l2_code_phys;
    us.asid       = t->asid;
    us.slot       = t->as_slot;
    EXIT_CRITICAL();

    if (valid) {
        user_space_destroy(&us);
    }
}

/**
 * @brief  真正释放任务的资源 (地址空间 / 内核栈 / TCB)
 *
 * 只在"这个任务不在 CPU 上, 也不在自己栈上"的时候调用。
 */
static void task_release(task_t *t)
{
    if (!t || t == &idle_tcb) {
        return;
    }

    task_release_space(t);

    /* 内核栈 */
    if (t->stack_base) {
        stack_free((u8 *)(uintptr_t)t->stack_base, t->stack_size);
        t->stack_base = NULL;
    }

    /* TCB 本身 (从 slab 来的) */
    slab_free(t);
}

/* =========================== 僵尸进程 / wait (v0.6 阶段10) =========================== */

/*
 * 父进程 wait 一个已经退出的子进程, 需要子进程的 exit_code。
 * 子进程不能在自己的栈上把自己的 TCB 和内核栈 free 掉, 所以退出时
 * 只标 TASK_EXITING; 真正变成 TASK_ZOMBIE 是 schedule() 切换前
 * 那一步的事。TCB 留在 tcb_list 里, 由父进程取走退出码后再
 * task_free_zombie 统一释放地址空间、内核栈和 TCB。
 */

static task_t *find_task_by_pid(u32 pid)
{
    u32 i;

    for (i = 0; i < tcb_count; i++) {
        if (tcb_list[i] && tcb_list[i]->pid == pid) {
            return tcb_list[i];
        }
    }
    return NULL;
}

static void task_unlink(task_t *t)
{
    u32 i;

    for (i = 0; i < tcb_count; i++) {
        if (tcb_list[i] == t) {
            u32 j;
            for (j = i; j + 1 < tcb_count; j++) {
                tcb_list[j] = tcb_list[j + 1];
            }
            tcb_count--;
            tcb_list[tcb_count] = NULL;
            break;
        }
    }
}

static void task_free_zombie(task_t *t)
{
    if (!t || t == &idle_tcb) {
        return;
    }

    /*
     * 地址空间也在这里还, 而不是在 task_exit 里。
     *
     * 父进程能跑到这里, 说明僵尸已经被 context_switch 换下去过,
     * 它那块内核栈不会再被碰。地址空间、栈、TCB 一起释放是安全的。
     */
    task_release_space(t);

    if (t->stack_base) {
        stack_free((u8 *)(uintptr_t)t->stack_base, t->stack_size);
        t->stack_base = NULL;
    }
    slab_free(t);
}

/**
 * @brief  把任务挂进延迟回收队列
 */
static void reclaim_push(task_t *t)
{
    if (reclaim_n < RECLAIM_MAX) {
        reclaim_list[reclaim_n++] = t;
    }
}

/**
 * @brief  回收所有"已经不是当前任务"的死任务
 *
 * 在 schedule() 开头调用。被杀的任务永远不可能再被选中, 所以只要
 * current_task 不是它, 就说明 CPU 已经不在它的栈上, 可以安全释放。
 */
static void reclaim_drain(void)
{
    task_t *todo[RECLAIM_MAX];
    u32 n = 0;
    u32 i;

    /*
     * 分两步: 先在关中断的情况下把待回收的任务从队列里摘下来,
     * 再开中断做真正的释放。
     *
     * task_release 要刷 TLB、动栈池和 slab, 时间不短。如果一边释放
     * 一边让 tick 进来, 中断里的 schedule() 会再次调用本函数,
     * 同一个任务就会被释放两次, 或者从队列里被静默丢掉。
     */
    ENTER_CRITICAL();

    i = 0;
    while (i < reclaim_n) {
        if (reclaim_list[i] == current_task) {
            i++;                    /* 就是自己, 还站在人家栈上, 下次再说 */
            continue;
        }

        todo[n++] = reclaim_list[i];
        reclaim_list[i] = reclaim_list[reclaim_n - 1];
        reclaim_n--;
    }

    EXIT_CRITICAL();

    for (i = 0; i < n; i++) {
        task_release(todo[i]);
    }
}

void task_kill(task_t *t)
{
    int self;

    if (!t || t == &idle_tcb || t->state == TASK_DEAD) {
        return;
    }

    /*
     * 僵尸的 TCB 归父进程 wait 处理。
     * 这里再"杀"一次会把父进程手里的退出码抹掉。
     */
    if (t->state == TASK_ZOMBIE) {
        return;
    }

    self = (t == current_task);

    ENTER_CRITICAL();

    if (t->state == TASK_READY || t->state == TASK_RUNNING) {
        ready_dequeue(t);
    }
    t->state = TASK_DEAD;

    task_unlink(t);

    /*
     * 自己杀自己: 现场还在自己的内核栈上, 不能当场回收。
     * 别的任务杀它: 它已经不在 CPU 上, 直接释放。
     *
     * 挂队列这一步必须留在临界区里。任务状态已经改成 DEAD, 也从
     * 就绪队列摘掉了, 如果这里开中断, 一个 tick 就可能把 CPU 切走,
     * 而它还没进回收队列 —— 它就再也不会被调度, 资源永久泄漏。
     * (这个窗口是实际踩出来的: 6 个任务退出, 偶尔只回收 5 个。)
     */
    if (self) {
        reclaim_push(t);
    }

    EXIT_CRITICAL();

    if (!self) {
        task_release(t);
    }
}

/* =========================== 信号投递 (v0.7 阶段2) =========================== */

/**
 * @brief  在临界区里把一条信号挂到目标任务上 (只置 pending, 不唤醒)
 *
 * v0.7 阶段9 从 task_signal_send_info 里抽出来: 调度器在子进程转
 * 僵尸时也要给父进程挂 SIGCHLD, 那里已经处在 schedule() 内部,
 * 不能再走唤醒/抢占路径, 否则会递归调度。
 *
 * 调用者负责进入/退出临界区。
 *
 * @return 0 成功, -EAGAIN 实时队列满
 */
static int sig_post_locked(task_t *t, u32 sig, u32 value, u32 sender,
                           u32 code, u32 addr)
{
    /*
     * v0.7 阶段4: 被忽略的信号连 pending 都不置。
     * sigaction 和 kill 可能并发 (比如一个任务刚装 SIG_IGN, 另一个
     * 正在发), 所以判断放在临界区里。
     */
    if (t->sig_ignore & (1u << sig)) {
        return 0;
    }

    /*
     * 实时信号排队, 普通信号合并。
     *
     * POSIX 的规则: 普通信号在 pending 期间再来一次只保留一份;
     * SIGRTMIN..SIGRTMAX 每次投递都占一个位置, handler 要跑同样
     * 的次数。这里用 sig_count 计数, 上限 MOS_SIG_MAXPENDING。
     *
     * v0.7 阶段8: 队列满不再静默丢弃, 返回 -EAGAIN 让发送方知道。
     * 普通信号已经 pending 时再发仍然返回 0 —— POSIX 的 kill/sigqueue
     * 对标准信号就是这么报的 (后来那份值丢掉, 但调用成功)。
     */
    if (sig >= MOS_SIGRTMIN && sig <= MOS_SIGRTMAX) {
        u32 rt;

        if (t->sig_count[sig] >= MOS_SIG_MAXPENDING) {
            return -EAGAIN;
        }

        rt = sig - MOS_SIGRTMIN;
        {
            u32 tail = (u32)t->sig_rt_head[rt] + t->sig_count[sig];
            u32 pos  = tail % MOS_SIG_MAXPENDING;

            /* 环形队列: 队头 + 已有份数 = 新一份的位置 */
            t->sig_rt_queue[rt][pos]  = value;
            t->sig_rt_sender[rt][pos] = sender;
            t->sig_rt_code[rt][pos]   = (u8)code;
            t->sig_rt_addr[rt][pos]   = addr;       /* 阶段12: 故障地址 */
        }
        t->sig_count[sig]++;
    } else if (!(t->sig_pending & (1u << sig))) {
        /*
         * 普通信号不排队: 已经 pending 时后到的 sigqueue 只当作
         * "一次重复投递", 值不覆盖 —— 和 Linux 的标准信号语义一致。
         */
        t->sig_count[sig]   = 1;
        t->sig_value[sig]   = value;
        t->sig_sender[sig]  = sender;
        t->sig_code[sig]    = (u8)code;
        t->sig_addr[sig]    = addr;             /* 阶段12: 故障地址 */
    }

    t->sig_pending |= (1u << sig);
    return 0;
}

/**
 * @brief  在临界区里唤醒"应该被这条信号打断"的任务 (v0.7 阶段11 抽出)
 *
 * 阶段3 的唤醒逻辑原本写在 task_signal_send_info 里。alarm 到期是
 * 在 tick 中断里投递信号的, 那里不能再走 printf/调度路径, 所以把
 * "改状态 + 放回就绪队列"单独抽出来共用。
 *
 * 只处理用户任务且信号未被屏蔽的情况。它只置 need_resched, 不调用
 * schedule() —— tick 中断返回时会统一调度, 在调度器内部调用也不会
 * 递归。
 *
 * @return 1 表示真的把任务从阻塞/睡眠里唤醒了
 */
static int sig_wake_locked(task_t *t, u32 sig)
{
    if (!t->is_user || (t->sig_blocked & (1u << sig))) {
        return 0;
    }

    if (t->sig_suspended && t->state == TASK_BLOCKED) {
        /*
         * sigsuspend 挂起的任务没有等待队列, 来一条能送达的信号就
         * 放回就绪队列; 真正的投递在返回用户态前做。
         */
        t->sig_suspended = 0;
        ready_enqueue(t);
        need_resched = 1;
        return 1;
    }

    if (t->state == TASK_BLOCKED || t->state == TASK_SLEEPING) {
        /*
         * SIGCHLD 唤醒 wait 不算被打断: 父进程就是来等子进程的,
         * 这次唤醒正是它要的结果 (阶段9)。其余信号打断阻塞,
         * 被阻塞的系统调用返回 -EINTR。
         */
        if (!(t->wait_active && sig == SIGCHLD)) {
            t->sig_interrupted = 1;
        }

        if (t->state == TASK_BLOCKED && t->block_remove) {
            t->block_remove(t->block_obj, t);
        }
        t->sleep_ticks  = 0;
        t->block_obj    = NULL;
        t->block_remove = NULL;

        ready_enqueue(t);   /* 内部把 state 改成 TASK_READY */
        need_resched = 1;
        return 1;
    }

    return 0;
}

/* =========================== 作业控制 (v0.7 阶段10) =========================== */

/*
 * SIGSTOP 的实现: 把任务从所有调度结构里摘出来, 状态改成 TASK_STOPPED。
 *
 * 它可能正在就绪队列里, 也可能阻塞在信号量上 —— 后者要调 block_remove
 * 摘链 (信号量会把预减的名额退回来), 否则 sem_post 时会对着一个已经
 * 不在链表里的任务操作。
 */
static void task_stop_one(task_t *t)
{
    if (!t || t == &idle_tcb) {
        return;
    }
    if (t->state == TASK_DEAD || t->state == TASK_ZOMBIE ||
        t->state == TASK_EXITING || t->state == TASK_STOPPED) {
        return;
    }

    if (t->state == TASK_READY || t->state == TASK_RUNNING) {
        ready_dequeue(t);
    }
    if (t->state == TASK_BLOCKED && t->block_remove) {
        t->block_remove(t->block_obj, t);
    }

    t->block_obj       = NULL;
    t->block_remove    = NULL;
    t->wait_active     = 0;
    t->wait_pid        = 0;
    t->sig_suspended   = 0;
    t->sig_interrupted = 0;
    t->sleep_ticks     = 0;
    t->state           = TASK_STOPPED;

    printf("[STOP] %s(pid %u) stopped\n", t->name, t->pid);
}

static void task_continue_one(task_t *t)
{
    if (!t || t == &idle_tcb || t->state != TASK_STOPPED) {
        return;
    }

    t->state = TASK_READY;
    ready_enqueue(t);

    printf("[STOP] %s(pid %u) continued\n", t->name, t->pid);
}

s32 task_signal_send(s32 pid, u32 sig)
{
    u32 sender = current_task ? current_task->pid : 0;

    return task_signal_send_info(pid, sig, 0, sender, SI_USER);
}

/*
 * v0.7 阶段12: 异常处理路径给自己挂一条同步信号。
 *
 * 不走 task_signal_send_info: 那会尝试唤醒/抢占当前任务, 而异常
 * 处理本来就站在当前任务的内核栈上, 返回用户态之前会统一投递。
 * 这里只置 pending, 真正的 handler 进入由 exception.c 调用
 * user_signal_check() 完成。
 */
s32 task_signal_self(u32 sig, u32 value, u32 code, u32 addr)
{
    s32 ret;

    if (!current_task || sig == 0 || sig >= MOS_NSIG) {
        return -EINVAL;
    }

    ENTER_CRITICAL();
    ret = sig_post_locked(current_task, sig, value, 0, code, addr);
    EXIT_CRITICAL();

    return ret;
}

s32 task_signal_queue(s32 pid, u32 sig, u32 value)
{
    u32 sender = current_task ? current_task->pid : 0;

    return task_signal_send_info(pid, sig, value, sender, SI_QUEUE);
}

s32 task_signal_send_info(s32 pid, u32 sig, u32 value, u32 sender, u32 code)
{
    task_t *t;
    int woke = 0;
    int preempt = 0;
    int ret;

    if (sig == 0 || sig >= MOS_NSIG) {
        return -EINVAL;
    }

    t = (pid == 0) ? current_task : find_task_by_pid((u32)pid);
    if (!t || t == &idle_tcb || t->state == TASK_DEAD ||
        t->state == TASK_ZOMBIE) {
        return -ESRCH;
    }

    /*
     * v0.7 阶段10: SIGSTOP / SIGCONT 直接改任务状态, 不挂 pending。
     * 它们没有可安装的 handler, 也不排队 —— POSIX 里 SIGSTOP 的
     * "默认动作"就是停止, 送多少次都只停一次。
     */
    if (sig == SIGSTOP) {
        ENTER_CRITICAL();
        task_stop_one(t);
        EXIT_CRITICAL();

        if (t == current_task) {
            schedule();         /* 停自己: 切走, 等 CONT 唤醒 */
        }
        return 0;
    }

    if (sig == SIGCONT) {
        int wake = 0;
        int need_switch = 0;
        u32 pgid = t->pgid;
        u32 i;

        ENTER_CRITICAL();
        /*
         * v0.7 阶段16: SIGCONT 发给组里任意一个进程, 同组的其它
         * 停止进程也一起恢复。作业控制 (fg/bg) 依赖这个语义 ——
         * 一条管道里的几个进程是同一组的, 只醒一个是半死状态。
         */
        for (i = 0; i < tcb_count; i++) {
            task_t *m = tcb_list[i];

            if (!m || m == &idle_tcb || !m->is_user || m->pgid != pgid) {
                continue;
            }
            if (m->state == TASK_STOPPED) {
                task_continue_one(m);
                wake = 1;
                if (current_task && m->priority < current_task->priority) {
                    need_switch = 1;
                }
            }
            /*
             * 恢复时丢掉还挂着的作业控制停止信号, 否则刚醒回来
             * 又会因为 pending 里的 SIGTSTP 被立刻停住。
             */
            m->sig_pending &= ~((1u << SIGSTOP) |
                                (1u << SIGTSTP) |
                                (1u << SIGTTIN) |
                                (1u << SIGTTOU));
        }
        EXIT_CRITICAL();

        if (wake && need_switch) {
            schedule();
        }
        return 0;
    }

    ENTER_CRITICAL();

    ret = sig_post_locked(t, sig, value, sender, code, 0);
    if (ret < 0) {
        EXIT_CRITICAL();
        return ret;
    }

    /*
     * v0.7 阶段3: 目标正阻塞、且这条信号没有被屏蔽 → 唤醒它。
     *
     * 只处理用户任务。用户任务的阻塞只有两种:
     *   - sem_wait: 在信号量的链表上, TCB 里有 block_remove 负责摘链
     *   - task_wait: 扫 TCB 找子进程, 没有等待队列, block_remove 为 NULL
     *
     * 被屏蔽的信号不唤醒, 留在 pending 里等 sigprocmask 解除屏蔽。
     */
    if (t->is_user) {
        woke = sig_wake_locked(t, sig);
        if (woke && current_task && t->priority < current_task->priority) {
            preempt = 1;
        }
    }

    /*
     * v0.7 阶段10: SIGKILL 必须能杀掉被停止的任务。
     *
     * 被 SIGSTOP 的任务不会主动从内核返回用户态, 光把 SIGKILL 放进
     * pending 它永远看不到。这里把它放回就绪队列, 下一次从系统调用
     * 返回时按默认动作终止 —— 走的是正常的僵尸路径, 父进程还能
     * wait 到退出码 -9。
     */
    if (sig == SIGKILL && t->state == TASK_STOPPED) {
        t->state = TASK_READY;
        ready_enqueue(t);
        if (current_task && t->priority < current_task->priority) {
            preempt = 1;
        }
    }

    EXIT_CRITICAL();

    if (woke) {
        printf("[SIG] %s: sig %u wakes blocked task pid %u\n",
               t->name, sig, t->pid);
    }
    if (preempt) {
        schedule();
    }

    return 0;
}

/* =========================== 进程组 (v0.7 阶段14) =========================== */

/*
 * 简化模型:
 *   - 新任务自成一组成员关系只有 pgid 一个整数, 没有组长链和会话。
 *   - setpgid 只允许改自己或自己的直接子进程; 目标组必须已经存在
 *     (组里至少有一个活着的用户任务), 或者目标就是进程自己。
 *   - killpg 把信号逐个发给组内所有活着的用户任务, 返回 0 表示
 *     至少发出了一份, 组不存在返回 -ESRCH。
 */
static int pgid_exists(u32 pgid)
{
    u32 i;

    for (i = 0; i < tcb_count; i++) {
        task_t *t = tcb_list[i];

        if (t && t != &idle_tcb && t->is_user && t->pgid == pgid &&
            t->state != TASK_DEAD && t->state != TASK_ZOMBIE) {
            return 1;
        }
    }
    return 0;
}

s32 task_setpgid(task_t *caller, s32 pid, s32 pgid)
{
    task_t *t;
    u32 newg;

    if (!caller) {
        return -EPERM;
    }
    if (pid < 0 || pgid < 0) {
        return -EINVAL;
    }

    t = (pid == 0) ? caller : find_task_by_pid((u32)pid);
    if (!t || t == &idle_tcb || t->state == TASK_DEAD ||
        t->state == TASK_ZOMBIE) {
        return -ESRCH;
    }
    /* 只能改自己, 或者自己的直接子进程 */
    if (t != caller && t->forked_from != caller->pid) {
        return -EPERM;
    }

    newg = (pgid == 0) ? t->pid : (u32)pgid;
    /* 加入一个已经有成员的组; 自成一组的条件天然满足 */
    if (newg != t->pid && !pgid_exists(newg)) {
        return -EPERM;
    }

    ENTER_CRITICAL();
    t->pgid = newg;
    EXIT_CRITICAL();
    return 0;
}

s32 task_getpgid(task_t *caller, s32 pid)
{
    task_t *t;

    if (!caller) {
        return -EPERM;
    }
    if (pid < 0) {
        return -EINVAL;
    }
    t = (pid == 0) ? caller : find_task_by_pid((u32)pid);
    if (!t || t == &idle_tcb || t->state == TASK_DEAD ||
        t->state == TASK_ZOMBIE) {
        return -ESRCH;
    }
    return (s32)t->pgid;
}

s32 task_killpg(task_t *caller, s32 pgid, u32 sig)
{
    u32 pids[32];
    u32 n = 0;
    u32 i;

    if (pgid <= 0) {
        return -EINVAL;
    }
    if (sig >= MOS_NSIG) {
        return -EINVAL;
    }

    /* 先快照组内 pid。发送过程中任务可能被抢占、退出, 快照让
     * 遍历不受 tcb_list 变化影响。 */
    ENTER_CRITICAL();
    for (i = 0; i < tcb_count && n < 32; i++) {
        task_t *t = tcb_list[i];

        if (t && t != &idle_tcb && t->is_user && t->pgid == (u32)pgid &&
            t->state != TASK_DEAD && t->state != TASK_ZOMBIE) {
            pids[n++] = t->pid;
        }
    }
    EXIT_CRITICAL();

    if (n == 0) {
        return -ESRCH;
    }
    if (sig == 0) {
        return 0;               /* 只检查组是否存在 */
    }

    for (i = 0; i < n; i++) {
        task_signal_send_info((s32)pids[i], sig, 0,
                              caller ? caller->pid : 0, SI_USER);
    }
    return 0;
}

/* =========================== 会话 (v0.7 阶段16) =========================== */

/*
 * setsid 的两条 POSIX 规则:
 *   - 调用者必须不是进程组组长 (pgid != pid)。否则失败返回 EPERM:
 *     组长新建会话等于把原组整个搬走, 组里其它成员没有组长了。
 *   - 成功后调用者成为新会话首进程, 同时自成一个新进程组,
 *     sid = pgid = pid。
 *
 * MOS 没有控制终端, 这里先只维护 sid/pgid; 将来的终端驱动再补
 * "脱离控制终端" 和会话首进程退出时的 SIGHUP。
 */
s32 task_setsid(task_t *caller)
{
    u32 sid;

    if (!caller || caller == &idle_tcb || !caller->is_user) {
        return -EPERM;
    }

    ENTER_CRITICAL();
    if (caller->pgid == caller->pid) {
        EXIT_CRITICAL();
        return -EPERM;
    }
    sid = caller->pid;
    caller->sid  = sid;
    caller->pgid = sid;
    EXIT_CRITICAL();

    return (s32)sid;
}

s32 task_getsid(task_t *caller, s32 pid)
{
    task_t *t;

    if (!caller) {
        return -EPERM;
    }
    if (pid < 0) {
        return -EINVAL;
    }
    t = (pid == 0) ? caller : find_task_by_pid((u32)pid);
    /*
     * 僵尸任务在父进程 wait 之前仍然存在, sid 还有意义 —— 查询
     * 一个刚退出、还没被回收的子进程的会话号是常见用法, 所以
     * 这里只排除彻底释放的 TASK_DEAD。
     */
    if (!t || t == &idle_tcb || t->state == TASK_DEAD) {
        return -ESRCH;
    }
    return (s32)t->sid;
}

/**
 * @brief  结束当前任务 (SYS_EXIT) — 永不返回
 *
 * 有父进程时变成僵尸: 地址空间当场还掉, TCB 和内核栈留着,
 * 等父进程 wait 取走 exit_code 再释放。
 * 没有父进程 (或父进程先退出了) 就和以前一样走延迟回收。
 */
void task_exit(s32 code) __attribute__((noreturn));

void task_exit(s32 code)
{
    task_t *self = current_task;
    task_t *parent = NULL;

    if (!self) {
        while (1) {
            __asm__ volatile("WFI");
        }
    }

    self->exit_code = code;

    ENTER_CRITICAL();

    if (self->forked_from != 0) {
        parent = find_task_by_pid(self->forked_from);
    }

    if (parent && parent != self) {
        /*
         * 只标成 TASK_EXITING, 不直接标 ZOMBIE。
         *
         * 这里还站在自己的内核栈上, 后面还要调 schedule()。如果现在
         * 就是 ZOMBIE, 父进程被 tick 切上来 wait 一下就把 TCB 和
         * 这块栈 free 了, 而本任务还在往里写 —— 实际表现是退出日志
         * 时有时无、地址空间槽位漏回收。
         *
         * 改成 ZOMBIE + 唤醒父进程放在 schedule() 里做, 那一步紧挨着
         * context_switch, 之前 sched_active 挡着所有重入。
         */
        printf("[EXIT] %s(pid %u) code=%d -> zombie, parent pid %u\n",
               self->name, self->pid, code, self->forked_from);

        if (self->state == TASK_READY || self->state == TASK_RUNNING) {
            ready_dequeue(self);
        }
        self->state = TASK_EXITING;

        EXIT_CRITICAL();
        schedule();

        while (1) {
            __asm__ volatile("WFI");
        }
    }

    EXIT_CRITICAL();

    /*
     * 孤儿进程: 先把它的僵尸子进程清掉, 再把还活着的子进程标记成
     * 孤儿 (forked_from = 0), 它们以后退出时走延迟回收。
     * 自己不能当场释放自己, 所以最后仍然交给 task_kill 的延迟队列。
     */
    for (;;) {
        task_t *zombie = NULL;
        u32 i;

        ENTER_CRITICAL();
        for (i = 0; i < tcb_count; i++) {
            task_t *t = tcb_list[i];
            if (!t || t->forked_from != self->pid) {
                continue;
            }
            if (t->state == TASK_ZOMBIE) {
                task_unlink(t);
                zombie = t;
                break;
            }
            t->forked_from = 0;
        }
        EXIT_CRITICAL();

        if (!zombie) {
            break;
        }
        task_free_zombie(zombie);
    }

    task_kill(self);

    /*
     * 切到下一个任务。current_task 已经被摘出就绪队列,
     * pick_next_task() 不会选中它, 所以这里不会返回。
     * 即使意外返回, 也只是在这个已死的栈上空转, 不会再碰用户态。
     */
    schedule();

    while (1) {
        __asm__ volatile("WFI");
    }
}

/**
 * @brief  等待子进程退出并取走退出码 (SYS_WAIT)
 *
 * 扫描 tcb_list 里 forked_from == 当前 pid 的任务:
 *   - 有僵尸 → 回收, 返回它的 pid
 *   - 有活的子进程 → 阻塞, 子进程退出时由 task_exit 唤醒
 *   - 没有子进程 → -ECHILD
 */
s32 task_wait(s32 pid, s32 *code)
{
    task_t *cur = current_task;
    u32 i;

    if (!cur || pid < 0) {
        return -EINVAL;
    }

    for (;;) {
        task_t *zombie = NULL;
        int any_child = 0;
        int pid_match = 0;

        ENTER_CRITICAL();

        /*
         * v0.7 阶段3: 被信号唤醒的 wait 按 -EINTR 返回。
         * 放在扫描子进程之前: 这次醒来不是子进程状态变了, 而是
         * 用户装了 handler 的信号到了, 应该让用户自己决定重不重试。
         */
        if (cur->sig_interrupted) {
            cur->sig_interrupted = 0;
            cur->wait_active = 0;
            cur->wait_pid = 0;
            EXIT_CRITICAL();
            return -EINTR;
        }

        for (i = 0; i < tcb_count; i++) {
            task_t *t = tcb_list[i];

            if (!t || t->forked_from != cur->pid) {
                continue;
            }

            any_child = 1;
            if (pid > 0 && (u32)pid == t->pid) {
                pid_match = 1;
            }

            if (!zombie && t->state == TASK_ZOMBIE &&
                (pid == 0 || (u32)pid == t->pid)) {
                zombie = t;
            }
        }

        if (pid > 0 && !pid_match) {
            cur->wait_active = 0;
            cur->wait_pid = 0;
            EXIT_CRITICAL();
            return -ECHILD;
        }

        if (zombie) {
            s32 c = zombie->exit_code;
            u32 zpid = zombie->pid;

            task_unlink(zombie);
            zombie->state = TASK_DEAD;
            cur->wait_active = 0;
            cur->wait_pid = 0;
            EXIT_CRITICAL();

            if (code) {
                *code = c;
            }

            printf("[WAIT] %s(pid %u) reaped child pid %u, exit code %d\n",
                   cur->name, cur->pid, zpid, c);

            task_free_zombie(zombie);
            return (s32)zpid;
        }

        if (!any_child) {
            cur->wait_active = 0;
            cur->wait_pid = 0;
            EXIT_CRITICAL();
            return -ECHILD;
        }

        /*
         * v0.7 阶段3: 和 sem_wait 一样, 阻塞前先检查信号。
         * 有可投递的信号就不睡了, 让返回路径先投递。
         */
        if (cur->sig_pending & ~cur->sig_blocked & 0xFFFFFFFEu) {
            cur->wait_active = 0;
            cur->wait_pid = 0;
            EXIT_CRITICAL();
            return -EINTR;
        }

        cur->wait_pid = (u32)pid;
        cur->wait_active = 1;
        cur->state = TASK_BLOCKED;
        ready_dequeue(cur);
        EXIT_CRITICAL();

        schedule();
    }
}
