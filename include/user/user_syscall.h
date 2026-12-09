/**
 * @file    user_syscall.h
 * @brief   用户态系统调用封装 (v0.6 阶段3)
 *
 * 用户态没有 libc, 也不能调用任何内核函数。这里用内联汇编把
 * "把参数放进 r0-r3 + 执行 SVC #num" 封装成普通 C 函数的样子。
 *
 * 约定 (和 kernel/syscall.h 一致):
 *   SVC 立即数 = 系统调用号, r0-r3 = 参数, 返回值在 r0。
 *
 * 为什么必须是 always_inline:
 *   这些函数会被内联进 .user_text 里的任务函数。如果编译器给它们
 *   单独生成一份代码, 那份代码会落在内核 .text (AP=01), 用户态调用时
 *   就会取指异常。always_inline 保证不会出现这种"半内核半用户"的代码。
 *
 * 用户态寄存器约定:
 *   内核在 svc_handler 里保存/恢复 r0-r12, 只改写 r0 (返回值),
 *   所以 r1-r12 对用户态是透明的, 不需要额外声明 clobber。
 */

#ifndef _MOS_USER_SYSCALL_H
#define _MOS_USER_SYSCALL_H

#include "lib/types.h"
#include "kernel/syscall.h"

/* 系统调用号和下面的 SVC 立即数必须同步修改 */
#if SYS_YIELD != 0
#error "SVC immediate for SYS_YIELD is stale"
#endif
#if SYS_EXIT != 1
#error "SVC immediate for SYS_EXIT is stale"
#endif
#if SYS_WRITE != 2
#error "SVC immediate for SYS_WRITE is stale"
#endif
#if SYS_SLEEP != 3
#error "SVC immediate for SYS_SLEEP is stale"
#endif
#if SYS_GETPID != 4
#error "SVC immediate for SYS_GETPID is stale"
#endif
#if SYS_SEM_WAIT != 5
#error "SVC immediate for SYS_SEM_WAIT is stale"
#endif
#if SYS_SEM_POST != 6
#error "SVC immediate for SYS_SEM_POST is stale"
#endif
#if SYS_GET_TTBR0 != 7
#error "SVC immediate for SYS_GET_TTBR0 is stale"
#endif
#if SYS_VM_STATS != 8
#error "SVC immediate for SYS_VM_STATS is stale"
#endif
#if SYS_FORK != 9
#error "SVC immediate for SYS_FORK is stale"
#endif
#if SYS_EXEC != 10
#error "SVC immediate for SYS_EXEC is stale"
#endif
#if SYS_WAIT != 11
#error "SVC immediate for SYS_WAIT is stale"
#endif
#if SYS_EXEC_ELF != 12
#error "SVC immediate for SYS_EXEC_ELF is stale"
#endif
#if SYS_SIGACTION != 13
#error "SVC immediate for SYS_SIGACTION is stale"
#endif
#if SYS_KILL != 14
#error "SVC immediate for SYS_KILL is stale"
#endif
#if SYS_SIGRETURN != 15
#error "SVC immediate for SYS_SIGRETURN is stale"
#endif
#if SYS_GETPPID != 16
#error "SVC immediate for SYS_GETPPID is stale"
#endif
#if SYS_SIGPROCMASK != 17
#error "SVC immediate for SYS_SIGPROCMASK is stale"
#endif
#if SYS_SIGACTION_EX != 19
#error "SVC immediate for SYS_SIGACTION_EX is stale"
#endif
#if SYS_SETPGID != 26
#error "SVC immediate for SYS_SETPGID is stale"
#endif
#if SYS_GETPGID != 27
#error "SVC immediate for SYS_GETPGID is stale"
#endif
#if SYS_KILLPG != 28
#error "SVC immediate for SYS_KILLPG is stale"
#endif

#define USYS_INLINE  static inline __attribute__((always_inline))

/** 让出 CPU (同优先级任务轮转) */
USYS_INLINE s32 usys_yield(void)
{
    register u32 r0 __asm__("r0") = 0;
    __asm__ volatile ("SVC #0" : "+r"(r0) : : "memory", "lr");
    return (s32)r0;
}

/** 结束当前任务 (code 会被父进程 wait 取走), 永不返回 */
USYS_INLINE __attribute__((noreturn)) void usys_exit(s32 code)
{
    register u32 r0 __asm__("r0") = (u32)code;
    __asm__ volatile ("SVC #1" : "+r"(r0) : : "memory", "lr");
    /* 内核不会返回到这里; 万一返回也只是死循环, 不再碰用户态数据 */
    while (1) {
        __asm__ volatile ("NOP");
    }
}

/** 输出 len 字节到串口, 返回写入字节数或负错误码 */
USYS_INLINE s32 usys_write(const char *buf, u32 len)
{
    register u32 r0 __asm__("r0") = (u32)(uintptr_t)buf;
    register u32 r1 __asm__("r1") = len;
    __asm__ volatile ("SVC #2" : "+r"(r0) : "r"(r1) : "memory", "lr");
    return (s32)r0;
}

/** 睡眠 ms 毫秒 (依赖系统 tick) */
USYS_INLINE s32 usys_sleep(u32 ms)
{
    register u32 r0 __asm__("r0") = ms;
    __asm__ volatile ("SVC #3" : "+r"(r0) : : "memory", "lr");
    return (s32)r0;
}

/** 取当前任务 pid */
USYS_INLINE s32 usys_getpid(void)
{
    register u32 r0 __asm__("r0") = 0;
    __asm__ volatile ("SVC #4" : "+r"(r0) : : "memory", "lr");
    return (s32)r0;
}

/** 等待信号量 (可能阻塞) */
USYS_INLINE s32 usys_sem_wait(u32 id)
{
    register u32 r0 __asm__("r0") = id;
    __asm__ volatile ("SVC #5" : "+r"(r0) : : "memory", "lr");
    return (s32)r0;
}

/** 释放信号量 */
USYS_INLINE s32 usys_sem_post(u32 id)
{
    register u32 r0 __asm__("r0") = id;
    __asm__ volatile ("SVC #6" : "+r"(r0) : : "memory", "lr");
    return (s32)r0;
}

/**
 * 读信号量当前计数 (v0.7 阶段10)。
 *
 * 有等待者时返回 0（计数为负不外露），所以它适合做"进度有没有
 * 增长"的判断，不适合判断有没有任务在等。
 */
USYS_INLINE s32 usys_sem_value(u32 id)
{
    register u32 r0 __asm__("r0") = id;
    __asm__ volatile ("SVC #22" : "+r"(r0) : : "memory", "lr");
    return (s32)r0;
}

/** 读取当前任务的 TTBR0 (页表基址), 调试/验证地址空间切换用 */
USYS_INLINE u32 usys_ttbr0(void)
{
    register u32 r0 __asm__("r0") = 0;
    __asm__ volatile ("SVC #7" : "+r"(r0) : : "memory", "lr");
    return r0;
}

/**
 * 取缺页/页框统计, 结果写进用户缓冲区 (out 指向 mm/vm.h 的 vm_stats_t)。
 *
 * 内核用 copy_to_user 写这块内存 —— 如果 out 指向一页还没碰过的栈,
 * 这次调用本身就会触发一次"内核代用户补页", 正好演示 vm_touch。
 */
USYS_INLINE s32 usys_vm_stats(void *out)
{
    register u32 r0 __asm__("r0") = (u32)(uintptr_t)out;
    __asm__ volatile ("SVC #8" : "+r"(r0) : : "memory", "lr");
    return (s32)r0;
}

/**
 * 复制当前进程 (v0.6 阶段8)。
 *
 * 父进程返回子进程 pid, 子进程返回 0, 失败返回负错误码。
 * 子进程拥有独立地址空间, 但已映射的页与父进程共享物理帧,
 * 直到任意一方写入才复制 (写时复制)。
 */
USYS_INLINE s32 usys_fork(void)
{
    register u32 r0 __asm__("r0") = 0;
    /**
 * 注意 clobber 列表: fork 的子进程从 fork_return_trampoline 返回,
 * 跳板按 AAPCS 把 r1-r3 和 r12 (ip) 清零。如果这里不声明, 编译器
 * 可能把某个值留在 ip 里跨 fork 使用 (v0.7 阶段13 的 sig_tramp
 * 就是这么丢的: 子进程拿到的 tramp 是 0)。
 */
    __asm__ volatile ("SVC #9" : "+r"(r0) : :
                      "memory", "lr", "r1", "r2", "r3", "r12");
    return (s32)r0;
}

/**
 * 简化版 exec (v0.6 阶段9)。
 *
 * entry 必须是用户代码段 (0x08000000-0x080FFFFF) 内的 4 字节对齐地址。
 * 成功时不返回, 当前任务从 entry 开始执行, 私有数据页和栈清空;
 * 失败返回负错误码。
 */
USYS_INLINE s32 usys_exec(u32 entry)
{
    register u32 r0 __asm__("r0") = entry;
    __asm__ volatile ("SVC #10" : "+r"(r0) : :
                      "memory", "lr", "r1", "r2", "r3", "r12");
    return (s32)r0;
}

/**
 * 等待子进程退出 (v0.6 阶段10)。
 *
 * pid=0 表示任意子进程。返回被回收的子进程 pid, 退出码写进 *code;
 * 没有子进程返回 -ECHILD。子进程还活着时阻塞, 退出时被唤醒。
 */
USYS_INLINE s32 usys_wait(s32 pid, s32 *code)
{
    register u32 r0 __asm__("r0") = (u32)pid;
    register u32 r1 __asm__("r1") = (u32)(uintptr_t)code;
    __asm__ volatile ("SVC #11" : "+r"(r0) : "r"(r1) : "memory", "lr");
    return (s32)r0;
}

/**
 * 从文件系统加载一个 ELF 并执行 (v0.6 阶段11)。
 *
 * path 是用户内存里的 NUL 结尾字符串。成功时不返回, 当前任务从
 * ELF 的 e_entry 开始执行, 旧程序的数据页/程序页全部释放;
 * 失败返回负错误码, 旧程序仍然完整。
 */
USYS_INLINE s32 usys_exec_elf(const char *path)
{
    register u32 r0 __asm__("r0") = (u32)(uintptr_t)path;
    __asm__ volatile ("SVC #12" : "+r"(r0) : :
                      "memory", "lr", "r1", "r2", "r3", "r12");
    return (s32)r0;
}

/**
 * 安装信号处理函数 (v0.7 阶段2)。
 *
 * @param sig      信号号 (SIGUSR1 / SIGUSR2 ...)
 * @param handler  用户处理函数地址; 0 = 恢复默认动作 (终止进程)
 * @param tramp    处理函数返回后进入的跳板地址, 里面执行 SVC SIGRETURN
 *
 * 进入 handler 时 r0 = 信号号、r1 = 信号值 (v0.7 阶段5, kill 发的
 * 信号值为 0)。用户态 LR 已经被内核填成 tramp, 所以处理函数正常
 * return 就会回到内核恢复被打断的现场。只关心信号号的处理函数可以
 * 只声明一个 int 参数, 多出来的 r1 会被忽略。
 */
USYS_INLINE s32 usys_sigaction(u32 sig, void (*handler)(int), void (*tramp)(void))
{
    register u32 r0 __asm__("r0") = sig;
    register u32 r1 __asm__("r1") = (u32)(uintptr_t)handler;
    register u32 r2 __asm__("r2") = (u32)(uintptr_t)tramp;
    __asm__ volatile ("SVC #13" : "+r"(r0) : "r"(r1), "r"(r2) : "memory", "lr");
    return (s32)r0;
}

/** 给 pid 发信号; pid=0 表示自己。 */
USYS_INLINE s32 usys_kill(s32 pid, u32 sig)
{
    register u32 r0 __asm__("r0") = (u32)pid;
    register u32 r1 __asm__("r1") = sig;
    __asm__ volatile ("SVC #14" : "+r"(r0) : "r"(r1) : "memory", "lr");
    return (s32)r0;
}

/** 信号处理函数的返回跳板: 恢复被打断的现场。 */
USYS_INLINE void usys_sigreturn(void)
{
    register u32 r0 __asm__("r0") = 0;
    __asm__ volatile ("SVC #15" : "+r"(r0) : : "memory", "lr");
}

/** 取父进程 pid (fork 出来的子进程才有, 否则 0)。 */
USYS_INLINE s32 usys_getppid(void)
{
    register u32 r0 __asm__("r0") = 0;
    __asm__ volatile ("SVC #16" : "+r"(r0) : : "memory", "lr");
    return (s32)r0;
}

/**
 * 读/改信号屏蔽字 (v0.7 阶段3)。
 *
 * how: SIG_BLOCK / SIG_UNBLOCK / SIG_SETMASK；set 是位图，
 * oldset 非 0 时写回修改前的屏蔽字。返回 0 或负错误码。
 */
USYS_INLINE s32 usys_sigprocmask(u32 how, u32 set, u32 *oldset)
{
    register u32 r0 __asm__("r0") = how;
    register u32 r1 __asm__("r1") = set;
    register u32 r2 __asm__("r2") = (u32)(uintptr_t)oldset;
    __asm__ volatile ("SVC #17" : "+r"(r0) : "r"(r1), "r"(r2) : "memory", "lr");
    return (s32)r0;
}

/**
 * 发一个带值的信号 (v0.7 阶段5)。
 *
 * handler 收到 r0 = 信号号、r1 = value; 装 SA_SIGINFO 时 r1 是指向
 * mos_siginfo_t 的指针, si_code = SI_QUEUE、si_pid = 发送者 pid。
 * 普通信号已经 pending 时后到的值会丢弃; 实时信号按 FIFO 排队,
 * 每个值都会投递一次。实时队列满时返回 -EAGAIN (v0.7 阶段8)。
 * pid=0 表示自己。
 */
USYS_INLINE s32 usys_sigqueue(s32 pid, u32 sig, u32 value)
{
    register u32 r0 __asm__("r0") = (u32)pid;
    register u32 r1 __asm__("r1") = sig;
    register u32 r2 __asm__("r2") = value;
    __asm__ volatile ("SVC #18" : "+r"(r0) : "r"(r1), "r"(r2) : "memory", "lr");
    return (s32)r0;
}

/**
 * 安装信号处理函数, 带 flags 和附加屏蔽字 (v0.7 阶段6, 阶段8 扩 flags)。
 *
 * @param flags  SA_NODEFER (1) handler 里不自动屏蔽当前信号
 *               SA_SIGINFO (2) handler 原型改成 handler(sig, siginfo, ucontext),
 *                              第二个参数指向信号帧里的 mos_siginfo_t,
 *                              第三个参数指向 mos_ucontext_t (v0.7 阶段13),
 *                              改里面的寄存器/PC/SP 会在 SIGRETURN 时生效
 *               SA_RESETHAND (4) handler 进入后处置方式复位成默认动作
 * @param mask   handler 执行期间额外屏蔽的信号位图
 *
 * 普通 usys_sigaction 等价于 flags=0、mask=0。未定义的位返回 -EINVAL。
 */
USYS_INLINE s32 usys_sigaction_ex(u32 sig, void (*handler)(int),
                                  void (*tramp)(void), u32 flags, u32 mask)
{
    register u32 r0 __asm__("r0") = sig;
    register u32 r1 __asm__("r1") = (u32)(uintptr_t)handler;
    register u32 r2 __asm__("r2") = (u32)(uintptr_t)tramp;
    register u32 r3 __asm__("r3") = flags;
    register u32 r4 __asm__("r4") = mask;
    __asm__ volatile ("SVC #19"
                      : "+r"(r0)
                      : "r"(r1), "r"(r2), "r"(r3), "r"(r4)
                      : "memory", "lr");
    return (s32)r0;
}

/**
 * 原子地换屏蔽字并挂起, 直到有可投递信号 (v0.7 阶段9)。
 *
 * set 是挂起期间使用的屏蔽字 (位图, 信号 0 保留)。换屏蔽字和
 * 挂起在同一个临界区里完成, 所以不会漏掉两步之间到达的信号。
 * 返回时恢复调用前的屏蔽字, 返回值为 -EINTR; 信号 handler 在
 * 返回用户态之后、本调用之后执行。
 */
USYS_INLINE s32 usys_sigsuspend(u32 set)
{
    register u32 r0 __asm__("r0") = set;
    __asm__ volatile ("SVC #20" : "+r"(r0) : : "memory", "lr");
    return (s32)r0;
}

/**
 * 取当前待处理信号位图 (v0.7 阶段9)。
 *
 * 被屏蔽但已到达的也算; 被 SIG_IGN 丢掉的不算。
 * 返回 0 或 -EFAULT。
 */
USYS_INLINE s32 usys_sigpending(u32 *set)
{
    register u32 r0 __asm__("r0") = (u32)(uintptr_t)set;
    __asm__ volatile ("SVC #21" : "+r"(r0) : : "memory", "lr");
    return (s32)r0;
}

/**
 * alarm(seconds) — seconds 秒后给当前任务发 SIGALRM (v0.7 阶段11)。
 *
 * 返回上一个 alarm 剩余的秒数 (向上取整), 没设置过返回 0。
 * seconds=0 取消当前的 alarm。alarm 会在到期时把睡眠/阻塞的任务
 * 唤醒, 所以 sleep() 可能提前返回 -EINTR。
 */
USYS_INLINE s32 usys_alarm(u32 seconds)
{
    register u32 r0 __asm__("r0") = seconds;
    __asm__ volatile ("SVC #23" : "+r"(r0) : : "memory", "lr");
    return (s32)r0;
}

/**
 * setitimer(initial_ms, interval_ms) — 毫秒精度的间隔定时器 (v0.7 阶段11)。
 *
 * initial_ms 后第一次发 SIGALRM; interval_ms > 0 时之后每隔这么久
 * 再发一次。setitimer(0, 0) 取消。
 */
USYS_INLINE s32 usys_setitimer(u32 initial_ms, u32 interval_ms)
{
    register u32 r0 __asm__("r0") = initial_ms;
    register u32 r1 __asm__("r1") = interval_ms;
    __asm__ volatile ("SVC #24" : "+r"(r0) : "r"(r1) : "memory", "lr");
    return (s32)r0;
}

/** 系统启动以来的毫秒数 (v0.7 阶段11, TICK_MS=1 时 tick 数即毫秒)。 */
USYS_INLINE u32 usys_uptime(void)
{
    register u32 r0 __asm__("r0") = 0;
    __asm__ volatile ("SVC #25" : "+r"(r0) : : "memory", "lr");
    return r0;
}

/**
 * 把任务加入进程组 (v0.7 阶段14)。
 *
 * pid=0 表示当前任务, pgid=0 表示以 pid 自己为组号新建一组。
 * 只允许改自己或自己的直接子进程; 目标组必须已经存在。
 * 新任务默认自成一组成员 (pgid = 自己的 pid), fork 继承父组。
 */
USYS_INLINE s32 usys_setpgid(s32 pid, s32 pgid)
{
    register u32 r0 __asm__("r0") = (u32)pid;
    register u32 r1 __asm__("r1") = (u32)pgid;
    __asm__ volatile ("SVC #26" : "+r"(r0) : "r"(r1) : "memory", "lr");
    return (s32)r0;
}

/** 取进程组号 (pid=0 表示自己); 任务不存在返回 -ESRCH。 */
USYS_INLINE s32 usys_getpgid(s32 pid)
{
    register u32 r0 __asm__("r0") = (u32)pid;
    __asm__ volatile ("SVC #27" : "+r"(r0) : : "memory", "lr");
    return (s32)r0;
}

/**
 * 给整个进程组发信号 (v0.7 阶段14)。
 *
 * 组内所有活着的用户任务各收一份; 组不存在返回 -ESRCH。
 * sig=0 只检查组是否存在。组里的发起者自己也会收到。
 */
USYS_INLINE s32 usys_killpg(s32 pgid, u32 sig)
{
    register u32 r0 __asm__("r0") = (u32)pgid;
    register u32 r1 __asm__("r1") = sig;
    __asm__ volatile ("SVC #28" : "+r"(r0) : "r"(r1) : "memory", "lr");
    return (s32)r0;
}

/**
 * 新建会话 (v0.7 阶段16)。
 *
 * 调用者成为新会话首进程, 同时自成一个新进程组, sid = pgid = pid。
 * 已经是进程组组长 (pgid == pid) 时返回 -EPERM —— 这条规则防止
 * 一个组的组长把整组"搬走"留下没有组长的成员。
 */
USYS_INLINE s32 usys_setsid(void)
{
    register u32 r0 __asm__("r0") = 0;
    __asm__ volatile ("SVC #29" : "+r"(r0) : : "memory", "lr");
    return (s32)r0;
}

/** 取会话号 (pid=0 表示自己); 任务不存在返回 -ESRCH。 */
USYS_INLINE s32 usys_getsid(s32 pid)
{
    register u32 r0 __asm__("r0") = (u32)pid;
    __asm__ volatile ("SVC #30" : "+r"(r0) : : "memory", "lr");
    return (s32)r0;
}

#endif /* _MOS_USER_SYSCALL_H */
