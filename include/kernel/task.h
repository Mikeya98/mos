/**
 * @file    task.h
 * @brief   MOS RTOS 任务管理与调度器接口
 *
 * 调度策略: 优先级抢占式 + O(1) 位图查找
 *   32 级优先级 (0=最高, 31=IDLE)
 *   ready_bitmap: 32-bit 位图, bit31=prio0, bit0=prio31
 *   pick_next_task() = __builtin_clz(ready_bitmap) → 1 个 CPU 周期
 */

#ifndef _MOS_TASK_H
#define _MOS_TASK_H

#include "lib/types.h"
#include "fs/vfs.h"
#include "kernel/user_prog.h"
#include "kernel/syscall.h"     /* 信号常量: MOS_NSIG / SIGRTMIN / MOS_RT_SIGS */

/* =========================== 常量 =========================== */
#define PRIO_COUNT      32         /* 优先级级数 */
#define PRIO_IDLE       (PRIO_COUNT - 1)  /* IDLE 优先级 = 31 */
#define TASK_NAME_MAX   32         /* 任务名最大长度 */
#define STACK_4K        4096       /* 4KB 栈 */
#define STACK_8K        8192       /* 8KB 栈 */

/* =========================== 任务状态 =========================== */
typedef enum {
    TASK_READY      = 0,   /* 就绪: 在就绪队列中等待 CPU */
    TASK_RUNNING    = 1,   /* 运行: 正在占用 CPU (即 current) */
    TASK_BLOCKED    = 2,   /* 阻塞: 等待信号量/互斥量 */
    TASK_SLEEPING   = 3,   /* 睡眠: 等待超时唤醒 */
    TASK_DEAD       = 4,   /* 终止: 任务已退出 */
    TASK_ZOMBIE     = 5,   /* 僵尸: 已退出, 等父进程 wait 回收 (v0.6 阶段10) */
    TASK_EXITING    = 6,   /* 正在退出: 已经离开就绪队列, 但还站在自己的内核栈上 */
    TASK_STOPPED    = 7    /* 已停止: SIGSTOP, 等 SIGCONT 唤醒 (v0.7 阶段10) */
} task_state_t;

/* =========================== 任务控制块 =========================== */
typedef struct task_struct {
    /* --- 基本信息 --- */
    u32             pid;           /* 任务 ID (分配时递增) */
    char            name[TASK_NAME_MAX];  /* 任务名 (调试用) */
    task_state_t    state;         /* 当前状态 */
    u32             priority;      /* 优先级 (0=最高, 31=最低) */

    /* --- 时间 --- */
    u32             sleep_ticks;   /* 剩余睡眠 tick 数 (>0 表示在睡觉) */
    /*
     * v0.7 阶段11: alarm / setitimer。
     *
     *   alarm_tick      到期时刻 (timer_get_ticks() 的绝对 tick), 0 = 未设置
     *   alarm_interval  重复间隔 (tick), 0 = 一次性
     *
     * 用绝对 tick 而不是倒计数, 是因为 tick 处理只需要比较一次,
     * 而且重新设置/取消时不用改遍历逻辑。fork 不继承 (POSIX),
     * exec 保留。
     */
    u32             alarm_tick;
    u32             alarm_interval;

    /* --- 上下文 --- */
    u32             sp;            /* 任务栈指针 (被换出时保存 sp 到这里) */
    u32             *stack_base;   /* 栈底 (用于溢出检测) */
    u32             stack_size;    /* 栈总大小 (字节) */

    /* --- 入口 --- */
    void            (*entry)(void);  /* 任务入口函数 */
    void            *arg;          /* 入口参数 (v0.1 简单, 不使用) */

    /* --- 链表 --- */
    struct task_struct *next;      /* 同优先级链表 / 等待队列的下一个 */
    struct task_struct *prev;      /* 双向链表 */

    /* --- 阻塞信息 --- */
    void            *block_obj;    /* 阻塞在哪个对象上 (信号量/互斥量) */

    /* --- 优先级继承 --- */
    u32             original_priority;  /* PI 提升前的原始优先级 */
    void            *held_mutex;   /* 当前持有的互斥量 (NULL = 没持有) */

    /* --- 文件系统 (v0.5) --- */
    file_desc_t     fd_table[MAX_FD_PER_TASK];  /* 每个任务的文件描述符表 */

    /* --- 用户态 (v0.6 阶段2) --- */
    u32             user_sp;       /* 用户态栈指针 (SP_usr, 首次进入时用) */
    /*
     * v0.7 阶段3: 用户态 LR (LR_usr) 也是 banked 寄存器。
     * 信号 handler 返回要靠它跳到 tramp; 如果任务在 handler 里被
     * 时钟中断切走, 别的任务会把它覆盖掉, 所以必须跟 SP 一样
     * 在每次上下文切换时保存/恢复。
     */
    u32             user_lr;
    u8              is_user;       /* 1=用户态任务 (USR), 0=内核态任务 (SVC) */

    /* --- 地址空间 (v0.6 阶段4) --- */
    /*
     * l1_phys 是上下文切换时要写进 TTBR0 的页表物理地址。
     * 内核态任务统一用内核主页表; 用户态任务各有一张独立页表。
     * l2 只在用户态任务上有意义, 内核任务为 0。
     *
     * 阶段6 之后数据页/栈页不再预分配, 具体映射见 l2 表。
     * pf_count 是本任务累计缺页次数 (调试/统计用)。
     */
    u32             l1_phys;
    u32             l2_phys;
    u32             l2_code_phys;   /* 程序区 (0x09000000) L2 表, 阶段11 */
    u32             pf_count;

    /* --- 页面换出 (v0.6 阶段7) ---
     * vm_clock 是轮转置换的起点, swap_out/swap_in 用于统计。 */
    u32             vm_clock;
    u32             swap_out;
    u32             swap_in;

    /* --- fork / 写时复制 (v0.6 阶段8) ---
     * cow_count 是写时复制了多少页; forked_from 记录父进程 pid,
     * 0 表示不是 fork 出来的。 */
    u32             cow_count;
    u32             forked_from;

    /* --- 进程组 / 会话 (v0.7 阶段14/16) ---
     * pgid 相同的一组任务可以一起收信号 (killpg)。新建任务自成一
     * 组 (pgid = 自己的 pid), fork 继承父进程的组, exec 保留。
     * sid 是会话号: setsid() 让一个非组长任务新建会话并自任组长,
     * sid = pgid = pid; fork 继承, exec 保留。MOS 没有终端, 会话
     * 目前承担两件事 —— 一组进程的逻辑归属, 以及将来的 SIGHUP。 */
    u32             pgid;
    u32             sid;

    /* --- 地址空间编号 (v0.6 阶段5) ---
     * asid 写进 TTBR0 低 8 位, 私有页按它打标签。内核任务用 0。
     * as_slot 是静态池槽位号, 任务退出时按它归还资源。
     * as_valid = 1 表示这几块物理资源还没还回去。 */
    u32             asid;
    u32             as_slot;
    u8              as_valid;

    /* --- 进程退出 / wait (v0.6 阶段10) ---
     * exit_code 在任务变成僵尸后由父进程取走。
     * wait_pid / wait_active 描述父进程此刻在等谁:
     *   wait_active=1 表示父进程正阻塞在 task_wait 上, 0 表示没有。
     *   光看 wait_pid 不够 —— 阻塞在信号量上的任务 wait_pid 也是 0,
     *   子进程退出时误唤醒会让父进程在 sem_wait 里凭空醒一次。 */
    s32             exit_code;
    u32             wait_pid;      /* 0 = 等任意子进程 */
    u8              wait_active;

    /* --- 信号 (v0.7 阶段2) ---
     * sig_handler[sig] != 0 表示用户装了处理函数, 0 = 默认动作 (终止)。
     * sig_tramp[sig] 是用户传入的返回到内核的跳板 (执行 SVC SIGRETURN),
     * 进入 handler 前会被填进用户态的 LR。
     * sig_pending 是待处理信号的位图, 在下一次从内核返回用户态时生效。
     *
     * v0.7 阶段3:
     *   sig_blocked    屏蔽字。被屏蔽的信号只挂 pending, 不投递。
     *   sig_interrupted 这次阻塞是被信号打断的, 阻塞中的系统调用
     *                  看到它要返回 -EINTR。
     *   block_remove   把本任务从等待队列摘下来的回调。信号量队列
     *                  和 fork/wait 的阻塞方式不一样, 由阻塞者自己填。
     *                  NULL 表示这种阻塞不在链表上 (task_wait)。 */
#define MOS_NSIG        32
    u32             sig_handler[MOS_NSIG];
    u32             sig_tramp[MOS_NSIG];
    u8              sig_flags[MOS_NSIG];   /* v0.7 阶段6: SA_NODEFER */
    u32             sig_mask[MOS_NSIG];    /* v0.7 阶段6: 自定义 sa_mask */
    u32             sig_pending;

    /*
     * v0.7 阶段4: 实时信号排队 + SIG_IGN。
     *
     *   sig_count[sig]  这条信号还有几份没投递。普通信号按 POSIX
     *                   语义合并成 1 份; SIGRTMIN..SIGRTMAX 最多排
     *                   MOS_SIG_MAXPENDING 份, 满了丢弃。
     *   sig_ignore      SIG_IGN 位图。被忽略的信号连 pending 都不置,
     *                   直接丢掉 —— 和 POSIX 一致。
     */
    u8              sig_count[MOS_NSIG];
    u32             sig_ignore;
    u32             sig_blocked;
    u8              sig_interrupted;
    /*
     * v0.7 阶段9: sigsuspend 挂起标志。
     *
     * sigsuspend 换完屏蔽字之后把任务挂起, 和普通阻塞的区别是:
     * 它没有等待队列 (block_remove 为 NULL), 唤醒条件只有"有未被
     * 屏蔽的信号到达"。sig_suspended 让 task_signal_send_info 认出
     * 这种情况, 否则任务会永远睡下去。
     */
    u8              sig_suspended;
    void          (*block_remove)(void *obj, struct task_struct *t);

    /*
     * v0.7 阶段5: 信号值 (sigqueue)。
     *
     * POSIX 的 sigqueue 允许发送时带一个 sigval。MOS 直接传 32 位整数,
     * handler 从 r1 拿到它 (r0 仍然是信号号)。
     *
     *   sig_value[sig]      普通信号的值。普通信号不排队: 已经 pending
     *                       时再 sigqueue 一次, 原来那份值保留 (和 Linux
     *                       一致, 后到的 sigval 丢掉)。
     *   sig_rt_queue[rt][]  实时信号的环形队列, 每个 RT 信号独立一条,
     *                       按 FIFO 投递; rt 下标是 sig - SIGRTMIN。
     *   sig_rt_head[rt]     队头位置。
     */
    u32             sig_value[MOS_NSIG];
    u32             sig_rt_queue[MOS_RT_SIGS][MOS_SIG_MAXPENDING];
    u8              sig_rt_head[MOS_RT_SIGS];

    /*
     * v0.7 阶段8: 发送方信息。
     *
     * 普通信号只有一份, 发送方存在 sig_sender/sig_code 里; 实时信号
     * 每一份都要单独记, 所以和值队列平行地开两条数组。sigqueue 与
     * kill 的区别就落在 si_code 上 (SI_QUEUE / SI_USER)。
     */
    u32             sig_sender[MOS_NSIG];
    u8              sig_code[MOS_NSIG];
    u32             sig_rt_sender[MOS_RT_SIGS][MOS_SIG_MAXPENDING];
    u8              sig_rt_code[MOS_RT_SIGS][MOS_SIG_MAXPENDING];

    /*
     * v0.7 阶段12: 硬件异常信号的故障地址 (si_addr)。
     *
     * 只有 SIGSEGV/SIGBUS 这类内核同步产生的信号会填, kill/sigqueue
     * 发的普通信号保持 0。和 sender/code 一样, 实时信号每一份单独存。
     */
    u32             sig_addr[MOS_NSIG];
    u32             sig_rt_addr[MOS_RT_SIGS][MOS_SIG_MAXPENDING];

    /* --- 程序映像 / 代码页按需装载 (v0.6 阶段12) ---
     * prog_valid=1 表示 0x09000000 窗口由一个 ELF 文件映射, 段表在
     * prog 里。缺页时按页读文件, 页表见 l2_code_phys。
     * elf_loads 是本任务累计按需装载的代码页数。 */
    prog_image_t    prog;
    u8              prog_valid;
    u32             elf_loads;

} task_t;

/* =========================== 公共 API =========================== */

/* === 任务管理 === */

/**
 * @brief  初始化任务子系统
 *
 * 操作:
 *   - 初始化 ready_bitmap = 0
 *   - 初始化所有就绪队列 = NULL
 *   - 创建 IDLE 任务 (优先级 PRIO_IDLE)
 */
void task_init(void);

/**
 * @brief  alarm(seconds) — 在 seconds 秒后给当前任务发 SIGALRM (v0.7 阶段11)
 *
 * @return 上一个 alarm 剩余的秒数 (向上取整); 没有设置过返回 0
 *
 * seconds=0 表示取消。新设置会覆盖旧的 alarm, 但不影响 interval timer
 * 设置的 alarm_interval —— 两者共用 TCB 里同一组字段, 后设置者生效。
 */
s32 task_alarm(u32 seconds);

/**
 * @brief  setitimer(initial_ms, interval_ms) — 毫秒精度的间隔定时器
 *
 * initial_ms 后第一次发 SIGALRM; interval_ms > 0 时之后每隔这么久
 * 再发一次, 直到用 setitimer(0,0) 取消。
 *
 * @return 0 成功, -EINVAL 参数超出范围
 */
s32 task_setitimer(u32 initial_ms, u32 interval_ms);

/**
 * @brief  创建一个新任务
 *
 * @param  entry       任务入口函数
 * @param  name        任务名 (调试用, 字符串)
 * @param  priority    优先级 (0=最高, 31=最低)
 * @param  stack_size  栈大小 (字节, 常用 STACK_4K)
 *
 * @return 新任务的 task_t 指针
 *
 * 操作:
 *   1. 从静态栈池分配栈
 *   2. 初始化栈帧 (伪造一个"被换出过"的上下文)
 *   3. 填充 TCB
 *   4. 加入就绪队列 (ready_enqueue)
 *   5. 如果新任务优先级 > 当前任务 → 标记 need_resched
 */
task_t *task_create(void (*entry)(void), const char *name,
                    u32 priority, u32 stack_size);

/**
 * @brief  创建一个用户态任务 (v0.6 阶段2)
 *
 * @param  entry        任务入口函数 (将在 USR 用户态执行)
 * @param  name         任务名
 * @param  priority     优先级 (0=最高)
 * @param  kstack_size  内核栈大小 (SVC 模式, 保存上下文/处理系统调用)
 * @param  ustack_size  用户栈大小 (USR 模式, 任务自身代码使用)
 *
 * @return 新任务的 task_t 指针, 失败返回 NULL
 *
 * 与 task_create 的区别:
 *   - 分配一套独立的用户地址空间: L1/L2 页表 + 4KB 数据页 + 64KB 栈,
 *     虚拟地址固定为 0x08000000 (代码) / 0x08100000 (数据) / 0x08101000 (栈)
 *   - 首次被调度到时, 内核先换 TTBR0 到本任务的页表, 再通过
 *     trampoline 切换到 USR 模式进入入口函数
 *   - 任务在用户态只能通过 SVC 系统调用 (见 kernel/syscall.h) 请求内核服务
 */
task_t *task_create_user(void (*entry)(void), const char *name,
                         u32 priority, u32 kstack_size, u32 ustack_size);

/**
 * @brief  复制当前用户任务 (fork, v0.6 阶段8)
 *
 * 子进程获得:
 *   - 一份新的地址空间, 已映射的页与父进程共享 (只读, 写时复制)
 *   - 一套新的 TCB / 内核栈
 *   - 与父进程相同的用户 PC 和用户栈
 *
 * 子进程第一次被调度时从 fork_return_trampoline 返回用户态,
 * fork() 的返回值为 0; 父进程的返回值是子进程 pid。
 *
 * @param  parent   父任务 (必须是用户态任务)
 * @param  user_pc  父进程 SVC 之后要返回的用户 PC (即 frame[13])
 * @return 子任务, 失败返回 NULL
 */
task_t *task_fork(task_t *parent, u32 user_pc, const u32 *parent_frame);

/** 把当前任务的 SP_usr 保存进 TCB (进入内核时调用) */
void task_save_user_sp(void);

/**
 * @brief  给当前任务挂一条同步信号 (v0.7 阶段12)
 *
 * 供异常处理路径使用: Data/Prefetch Abort 判定"补不了"之后, 不是
 * 直接杀任务, 而是先挂一条 SIGSEGV/SIGBUS 并把故障地址填进 si_addr。
 * 调用者随后用 user_signal_check() 投递 —— 有 handler 就进 handler,
 * 没有就按默认动作终止。
 *
 * 不发唤醒/抢占: 任务正在自己的内核栈上处理异常, 返回用户态时
 * 会走统一的信号投递点。
 *
 * @return 0 成功, -EAGAIN 实时队列满 (异常信号不是实时信号, 不会发生)
 */
s32 task_signal_self(u32 sig, u32 value, u32 code, u32 addr);

/* === 调度器 === */

/**
 * @brief  检查是否需要调度, 如果需要则执行 context_switch
 *
 * 在以下时机调用:
 *   - 中断返回前 (irq_handler 末尾)
 *   - task_create 后 (新任务可能更高优先级)
 *   - sem_post 后 (被唤醒者可能更高优先级)
 *   - task_yield 中 (主动放弃 CPU)
 *
 * 算法:
 *   next = pick_next_task()
 *   if next != current: context_switch(current, next)
 */
void schedule(void);

/**
 * @brief  启动调度器 (永不返回)
 *
 * 调用前提: 至少已创建 IDLE 任务 + 1 个用户任务
 *
 * 操作:
 *   - 选最高优先级任务
 *   - 切换到该任务的上下文
 *   - 从该任务的入口函数开始执行
 */
void sched_start(void);

/**
 * @brief  获取当前正在运行的任务
 */
task_t *get_current(void);

/* === 任务控制 === */

/**
 * @brief  让当前任务睡眠指定毫秒
 * @param  ms  睡眠时长 (毫秒)
 * @return 0 正常睡醒; -EINTR 被信号提前唤醒
 *
 * 操作:
 *   1. 设置 current->sleep_ticks = ms / TICK_MS
 *   2. 状态改为 TASK_SLEEPING
 *   3. 从就绪队列移除
 *   4. 调用 schedule()
 */
s32 task_sleep(u32 ms);

/**
 * @brief  主动放弃 CPU (让给同优先级下一个任务)
 */
void task_yield(void);

/**
 * @brief  结束当前任务 (SYS_EXIT 的实现)
 *
 * 有父进程: 变成 TASK_ZOMBIE, 保留 TCB 和内核栈等父进程 wait 回收;
 * 地址空间当场释放 (页表/页框/swap 槽已经不用了)。
 * 没有父进程: 走延迟回收队列, 由调度器下次切换时释放。
 *
 * 函数永不返回 — 当前任务的内核栈连同这次调用的现场一起被丢弃。
 *
 * @param  code  退出码, 父进程 wait 时取走
 */
void task_exit(s32 code) __attribute__((noreturn));

/**
 * @brief  等待子进程退出并取走退出码 (SYS_WAIT 的实现)
 *
 * @param  pid   要等的子进程 pid, 0 = 任意子进程
 * @param  code  输出参数, 子进程的退出码
 * @return 被回收的子进程 pid; 没有子进程返回 -ECHILD
 *
 * 有僵尸子进程就直接回收; 没有就阻塞, 子进程退出时唤醒。
 */
s32 task_wait(s32 pid, s32 *code);

/**
 * @brief  杀死指定任务 (异常处理用)
 *
 * 只做状态清理: 从就绪队列 / TCB 列表移除, 状态置 DEAD。
 * 不触发调度 — 由调用者在合适的时机调用 schedule()。
 *
 * @param  t  目标任务 (NULL / IDLE 时直接返回)
 */
void task_kill(task_t *t);

/**
 * @brief  给指定任务投递一个信号 (v0.7 阶段2 SYS_KILL 的实现)
 *
 * @param  pid  目标任务 pid, 0 表示当前任务
 * @param  sig  信号号 1..31
 * @return 0 成功, -1 没有这个任务 (由 SYS_KILL 翻译成 -ESRCH)
 *
 * 只置 pending 位; 如果目标正阻塞在信号量/wait 上、且这条信号
 * 没有被屏蔽, 会把它唤醒并让阻塞的系统调用返回 -EINTR。
 */
s32 task_signal_send(s32 pid, u32 sig);

/** 发一个带值的信号 (v0.7 阶段5); task_signal_send 等于 value=0 */
s32 task_signal_queue(s32 pid, u32 sig, u32 value);

/**
 * @brief  发送信号并记录发送方 (v0.7 阶段8)
 *
 * @param  sender  发送者 pid, 写进 si_pid
 * @param  code    SI_USER (kill) 或 SI_QUEUE (sigqueue)
 * @return 0 成功, -ESRCH 目标不存在, -EAGAIN 实时队列已满
 *
 * task_signal_send / task_signal_queue 是它的两个薄封装, 默认把当前
 * 任务当作发送者。队列满时旧实现静默丢弃, 现在把 -EAGAIN 返回给用户。
 */
s32 task_signal_send_info(s32 pid, u32 sig, u32 value, u32 sender, u32 code);

/* --- 进程组 (v0.7 阶段14) ---
 *
 * 简化实现：没有会话。新任务自成一组成员关系只有 pgid 一个整数。
 * setpgid 只允许改"自己"或"自己的直接子进程"，目标组必须已经
 * 存在（即组里至少有一个活着的用户任务）。 */
s32 task_setpgid(task_t *caller, s32 pid, s32 pgid);
s32 task_getpgid(task_t *caller, s32 pid);
s32 task_killpg(task_t *caller, s32 pgid, u32 sig);

/* v0.7 阶段16: 会话 */
s32 task_setsid(task_t *caller);
s32 task_getsid(task_t *caller, s32 pid);

/* === 睡眠中断处理 (由 timer_isr 触发) === */

/**
 * @brief  处理一次系统 tick (由 timer_isr 调用)
 *
 * 操作:
 *   1. 遍历所有 TASK_SLEEPING 任务, 递减 sleep_ticks
 *   2. sleep_ticks 减到 0 的 → 状态改为 TASK_READY → 放回就绪队列
 */
void sys_tick_handler(void);

/* === 内部 API (sched_asm.S 需要) === */

/**
 * @brief  上下文切换: 保存 current 上下文, 恢复 next 上下文
 * @param  old  当前任务
 * @param  new  要切换到的任务
 *
 * 汇编实现 (见 src/kernel/sched_asm.S)
 * 保存: r4-r11, lr, sp → old 的内核栈
 * 恢复: new 的内核栈 → r4-r11, lr, sp
 */
void context_switch(task_t *old, task_t *new);

/**
 * @brief  将任务加入就绪队列
 */
void ready_enqueue(task_t *t);

/**
 * @brief  将任务从就绪队列移除
 */
void ready_dequeue(task_t *t);

/**
 * @brief  O(1) 选择最高优先级的就绪任务
 * @return 最高优先级的就绪任务, 无任务时返回 IDLE
 */
task_t *pick_next_task(void);

/**
 * @brief  动态修改任务优先级 (用于优先级继承)
 * @param  t            目标任务
 * @param  new_priority 新的优先级值
 *
 * 如果任务在就绪队列中 → 先移出, 改优先级, 再放回新优先级队列。
 * 如果任务是 RUNNING/BLOCKED → 只改字段。
 *
 * 注意: 此函数不检查 new_priority 是否有效, 调用者保证。
 *       不触发 schedule(), 由调用者决定是否需要重新调度。
 */
void task_change_priority(task_t *t, u32 new_priority);

/**
 * @brief  标记需要重新调度 (供 IPC/中断使用)
 */
void sched_request(void);

#endif /* _MOS_TASK_H */
