/**
 * @file    usermain.c
 * @brief   用户态 demo 任务 (v0.6 阶段4) — 独立地址空间 / 系统调用 / 异常恢复
 *
 * 这里的函数全部放在 .user_text 段 (链接到 0x08000000), 在 USR 模式下
 * 执行, 只能通过 SVC 进内核。不能调用 printf / memcpy 等内核函数,
 * 也不能直接读内核里的字符串 —— 内核区在页表里是 AP=01, 用户态访问
 * 会触发 Permission Fault (Data Abort)。
 *
 * 每个任务有自己的页表, 相同的虚拟地址指向不同的物理页:
 *   0x08000000  用户代码 (共享, 用户只读)
 *   0x08100000  私有数据页 (1 页, 首次访问时分配)
 *   0x08101000  栈保护页 (永远 fault)
 *   0x08102000  栈底, 栈从 0x08200000 向下长, 最多 1016KB
 *
 * 演示八个场景:
 *   u_waiter   — 调 sem_wait 阻塞, 被 u_worker 唤醒
 *   u_worker   — 正常系统调用: getpid / write / sem_post
 *   u_fault    — 直接读内核地址 → Data Abort → 任务被杀, 系统继续跑
 *   u_badptr   — 把内核指针/未映射地址传给 sys_write → copy_from_user 返回 EFAULT
 *   u_iso_a    — 独立地址空间: 写自己的 0x08100000, 等 u_iso_b 跑完再读回
 *   u_iso_b    — 独立地址空间: 写同一虚拟地址, 两边互不影响
 *   u_fork     — fork + 写时复制: 父子共享页, 谁写谁复制
 *   u_exec     — exec: 清空私有地址空间, 从新入口重新开始
 *   u_elf      — exec_elf: 从 RAM 盘读 ELF, 装进 0x09000000 执行;
 *                第二次执行同一文件时只读代码页命中文件页缓存
 *   u_wait     — wait/僵尸: 子进程退出保留退出码, 父进程回收
 *   u_demand   — 按需分页: 数据页/栈页都是第一次访问才分配
 *   u_overflow — 写栈保护页 → 内核判定栈溢出, 杀掉任务
 *   u_swap     — 页框池耗尽 → 把页换出到 swap 区, 再读回来校验
 *   u_segv     — 异常信号: SIGSEGV 的 si_addr/si_code 与默认终止
 *   u_pgrp     — 进程组: setpgid/getpgid/killpg 定向发信号与整组终止
 *   u_signal   — 信号: handler 投递 / sigreturn / 默认终止 /
 *                屏蔽字 / 信号唤醒阻塞在 sem_wait 上的任务 (-EINTR)
 */

#include "lib/types.h"
#include "lib/printf.h"
#include "kernel/task.h"
#include "kernel/syscall.h"
#include "user/user.h"
#include "user/user_syscall.h"
#include "mm/mmu.h"
#include "mm/addr_space.h"
#include "mm/vm.h"
#include "mm/frame.h"
#include "mm/swap.h"
#include "mm/page_cache.h"

/* =========================== 段属性 =========================== */
#define USER_TEXT   __attribute__((section(".user_text")))
#define USER_RODATA __attribute__((section(".user_rodata")))

/* =========================== 用户态字符串 =========================== */
/*
 * 必须显式放进 .user_rodata。
 * 普通字符串字面量会进内核 .rodata (AP=01), 用户态读它会 Data Abort。
 */
static const char msg_wait[]   USER_RODATA = "[user] u_waiter: sem_wait(0) — should block here\n";
static const char msg_woken[]  USER_RODATA = "[user] u_waiter: woken by u_worker, exiting\n";

static const char msg_work1[]  USER_RODATA = "[user] u_worker: getpid() > 0, stack top at 0x08200000 (on-demand pages)\n";
static const char msg_work2[]  USER_RODATA = "[user] u_worker: sem_post(0) done, exiting\n";
static const char msg_stackbad[] USER_RODATA = "[user] u_worker: private stack check FAILED\n";

static const char msg_fault1[] USER_RODATA = "[user] u_fault : now reading kernel address 0x00100000 ...\n";
static const char msg_fault2[] USER_RODATA = "[user] u_fault : still alive — isolation FAILED!\n";

/* 阶段12: 异常信号 SIGSEGV/SIGBUS */
static const char msg_sv1[] USER_RODATA = "[user] u_segv  : SIGSEGV handler installed (SA_SIGINFO, si_addr)\n";
static const char msg_sv2[] USER_RODATA = "[user] u_segv  : kernel address caught: si_addr/si_code OK\n";
static const char msg_sv3[] USER_RODATA = "[user] u_segv  : write to code page caught (SEGV_ACCERR)\n";
static const char msg_sv4[] USER_RODATA = "[user] u_segv  : jump to unmapped address caught (SEGV_MAPERR)\n";
static const char msg_sv5[] USER_RODATA = "[user] u_segv  : default action terminated child with -11\n";
static const char msg_sv6[] USER_RODATA = "[user] u_segv  : handler got WRONG si_addr/si_code\n";
static const char msg_sv7[] USER_RODATA = "[user] u_segv  : sigaction FAILED\n";
static const char msg_sv8[] USER_RODATA = "[user] u_segv  : wait returned unexpected status\n";
static const char msg_sv9[] USER_RODATA = "[user] u_segv  : ucontext skip: handler moved PC past the faulting load\n";
static const char msg_sv10[] USER_RODATA = "[user] u_segv  : ucontext change did NOT take effect\n";

static const char msg_bad1[]   USER_RODATA = "[user] u_badptr: passing kernel pointer 0x00100000 to sys_write\n";
static const char msg_bad2[]   USER_RODATA = "[user] u_badptr: rejected with negative errno — pointer check OK\n";
static const char msg_bad3[]   USER_RODATA = "[user] u_badptr: accepted — copy_from_user FAILED!\n";
static const char msg_bad4[]   USER_RODATA = "[user] u_badptr: passing unmapped 0x08200000 to sys_write\n";
static const char msg_bad5[]   USER_RODATA = "[user] u_badptr: unmapped page rejected by page-table walk\n";
static const char msg_bad6[]   USER_RODATA = "[user] u_badptr: unmapped page accepted — walk FAILED!\n";

static const char msg_nl[]     USER_RODATA = "\n";
static const char msg_isa_ttbr[] USER_RODATA = "[user] u_iso_a : my TTBR0|ASID = ";
static const char msg_isb_ttbr[] USER_RODATA = "[user] u_iso_b : my TTBR0|ASID = ";

static const char msg_isa1[]   USER_RODATA = "[user] u_iso_a : wrote A to my 0x08100000, waiting for B\n";
static const char msg_isa2[]   USER_RODATA = "[user] u_iso_a : read back A — address spaces are separate\n";
static const char msg_isa3[]   USER_RODATA = "[user] u_iso_a : read back B — SHARED MEMORY, isolation FAILED!\n";

static const char msg_isb1[]   USER_RODATA = "[user] u_iso_b : wrote B to the same virtual address\n";
static const char msg_isb2[]   USER_RODATA = "[user] u_iso_b : read back B — my own page\n";
static const char msg_isb3[]   USER_RODATA = "[user] u_iso_b : read back A — SHARED MEMORY, isolation FAILED!\n";

static const char msg_dm1[]    USER_RODATA = "[user] u_demand : first write to data page 0x08100000 ...\n";
static const char msg_dm2[]    USER_RODATA = "[user] u_demand : data page OK, now recursing 8 levels (touching stack pages)\n";
static const char msg_dm3[]    USER_RODATA = "[user] u_demand : asking kernel for vm stats (buffer on an untouched page)\n";
static const char msg_dm_f[]   USER_RODATA = "[user] u_demand : faults        = ";
static const char msg_dm_p[]   USER_RODATA = "[user] u_demand : mapped pages  = ";
static const char msg_dm_ff[]  USER_RODATA = "[user] u_demand : frames free   = ";
static const char msg_dm_ft[]  USER_RODATA = "[user] u_demand : frames total  = ";
static const char msg_dm_er[]  USER_RODATA = "[user] u_demand : vm_stats syscall FAILED\n";

static const char msg_of1[]    USER_RODATA = "[user] u_overflow: writing the guard page 0x08101000 ...\n";
static const char msg_of2[]    USER_RODATA = "[user] u_overflow: still alive — guard page FAILED!\n";

static const char msg_sw1[]    USER_RODATA = "[user] u_swap  : free frames + 8 = pages to touch: ";
static const char msg_sw2[]    USER_RODATA = "[user] u_swap  : wrote all pages, now reading back (swapped pages fault in) ...\n";
static const char msg_sw3[]    USER_RODATA = "[user] u_swap  : read back OK — every page kept its pattern\n";
static const char msg_sw4[]    USER_RODATA = "[user] u_swap  : read back MISMATCH — swap corrupted a page!\n";
static const char msg_sw5[]    USER_RODATA = "[user] u_swap  : faults          = ";
static const char msg_sw6[]    USER_RODATA = "[user] u_swap  : mapped pages    = ";
static const char msg_sw7[]    USER_RODATA = "[user] u_swap  : frames free     = ";
static const char msg_sw8[]    USER_RODATA = "[user] u_swap  : swap out / in   = ";
static const char msg_sw9[]    USER_RODATA = "[user] u_swap  : swap used/total = ";
static const char msg_sw_err[] USER_RODATA = "[user] u_swap  : vm_stats syscall FAILED\n";
static const char msg_empty[]  USER_RODATA = "";

#define SAY(s)  usys_write((s), (u32)(sizeof(s) - 1))

/**
 * 用户态自己拼字符串: 输出 "prefix 0xXXXXXXXX suffix"。
 *
 * 用户代码没有 libc, printf 也在内核区, 所以十六进制转换得自己写。
 * 缓冲区放在用户栈上 —— 顺便又用了一次私有的栈页。
 */
static void USER_TEXT say_hex(const char *prefix, u32 val, const char *suffix)
{
    char buf[64];
    u32 n = 0;
    u32 i;

    for (i = 0; prefix[i] && n < 48; i++) {
        buf[n++] = prefix[i];
    }
    buf[n++] = '0';
    buf[n++] = 'x';
    for (i = 0; i < 8; i++) {
        u32 nib = (val >> (28u - i * 4u)) & 0xFu;
        buf[n++] = (char)((nib < 10u) ? ('0' + nib) : ('A' + nib - 10u));
    }
    for (i = 0; suffix[i] && n < 63; i++) {
        buf[n++] = suffix[i];
    }

    usys_write(buf, n);
}

/* =========================== 用户任务 =========================== */

/**
 * 等待信号量: 先阻塞, 被 u_worker post 之后才继续。
 * 用来验证"用户任务在内核里阻塞/被唤醒"这条路径。
 */
static void USER_TEXT u_waiter(void)
{
    SAY(msg_wait);
    usys_sem_wait(0);       /* 阻塞: 内核把它从就绪队列摘掉 */
    SAY(msg_woken);
    usys_exit(0);
}

/**
 * 正常系统调用: getpid + write + sem_post。
 * 顺便验证私有栈: 局部变量地址必须落在本任务的栈页里。
 */
static void USER_TEXT u_worker(void)
{
    volatile u32 stack_probe[4];
    u32 sp_addr;
    s32 pid;
    int ok;

    sp_addr = (u32)(uintptr_t)&stack_probe[0];
    stack_probe[0] = 0x5A5A1234u;
    stack_probe[1] = stack_probe[0] ^ 0xFFFFFFFFu;

    ok = (sp_addr >= USER_STACK_VADDR) && (sp_addr < USER_STACK_TOP) &&
         (stack_probe[0] == 0x5A5A1234u) &&
         (stack_probe[1] == 0xA5A5EDCBu);

    pid = usys_getpid();

    if (pid > 0 && ok) {
        SAY(msg_work1);
    } else {
        SAY(msg_stackbad);
    }

    usys_sem_post(0);       /* 唤醒 u_waiter */
    SAY(msg_work2);
    usys_exit(0);
}

/**
 * 越权访问: 读内核向量表所在的 0x00100000。
 * 内核区 AP=01, 用户态读 → Permission Fault → Data Abort,
 * 异常处理打印现场后杀掉本任务, 其他任务继续运行。
 */
static void USER_TEXT u_fault(void)
{
    volatile u32 *kernel_addr = (volatile u32 *)0x00100000u;
    u32 value;

    SAY(msg_fault1);

    value = *kernel_addr;   /* ← 这里触发 Data Abort */
    (void)value;

    SAY(msg_fault2);
    usys_exit(0);
}

/*
 * 阶段12: 同步异常信号。
 *
 * 四种故障各开一个子进程 (handler 直接 exit, 不能复用一个进程):
 *   1. 读内核地址        → Data Abort permission fault → SIGSEGV/ACCERR
 *   2. 写只读代码页      → COW 补不了             → SIGSEGV/ACCERR
 *   3. 跳到未映射地址    → Prefetch Abort          → SIGSEGV/MAPERR
 *   4. 恢复默认动作再触发 → 没有 handler, 任务以 -11 终止
 *
 * 前三种由 handler 比对 si_addr/si_code, 对得上就 exit(42)。
 */
static void USER_TEXT sig_handler_segv(int sig, mos_siginfo_t *info);
static void USER_TEXT sig_handler_fix(int sig, mos_siginfo_t *info,
                                      mos_ucontext_t *uc);
static void USER_TEXT sig_tramp(void);

static void USER_TEXT u_segv(void)
{
    volatile u32 *p = (volatile u32 *)(uintptr_t)USER_DATA_VADDR;
    s32 child;
    s32 code;

    SAY(msg_sv1);
    if (usys_sigaction_ex(SIGSEGV, (void (*)(int))sig_handler_segv,
                          sig_tramp, SA_SIGINFO, 0) < 0) {
        SAY(msg_sv7);
        usys_exit(0);
    }

    /* ---------- 1. 读内核地址: 权限错误 ---------- */
    child = usys_fork();
    if (child == 0) {
        p[5] = 0x00100000u;
        p[6] = SEGV_ACCERR;
        (void)*(volatile u32 *)0x00100000u;
        usys_exit(1);
    }
    if (child < 0) { SAY(msg_sv8); usys_exit(0); }
    code = 0;
    usys_wait(child, &code);
    if (code == 42) SAY(msg_sv2); else SAY(msg_sv6);

    /* ---------- 2. 写只读代码页: COW 失败 ---------- */
    child = usys_fork();
    if (child == 0) {
        p[5] = 0x08000000u;
        p[6] = SEGV_ACCERR;
        *(volatile u32 *)0x08000000u = 0;
        usys_exit(1);
    }
    if (child < 0) { SAY(msg_sv8); usys_exit(0); }
    code = 0;
    usys_wait(child, &code);
    if (code == 42) SAY(msg_sv3); else SAY(msg_sv6);

    /* ---------- 3. 跳到未映射地址: 取指失败 ---------- */
    child = usys_fork();
    if (child == 0) {
        void (*bad_entry)(void) = (void (*)(void))0x09080000u;

        /* 程序窗口里没有 ELF 的一页 → 取指 page translation fault */
        p[5] = 0x09080000u;
        p[6] = SEGV_MAPERR;
        bad_entry();            /* ← Prefetch Abort */
        usys_exit(1);
    }
    if (child < 0) { SAY(msg_sv8); usys_exit(0); }
    code = 0;
    usys_wait(child, &code);
    if (code == 42) SAY(msg_sv4); else SAY(msg_sv6);

    /* ---------- 4. 恢复默认动作: SIGSEGV 终止进程 ---------- */
    child = usys_fork();
    if (child == 0) {
        usys_sigaction(SIGSEGV, 0, 0);
        (void)*(volatile u32 *)0x00100000u;
        usys_exit(1);
    }
    if (child < 0) { SAY(msg_sv8); usys_exit(0); }
    code = 0;
    usys_wait(child, &code);
    if (code == -11) SAY(msg_sv5); else SAY(msg_sv8);

    /*
     * ---------- 5. ucontext: 改 PC 跳过故障指令 ----------
     *
     * 和前面四组不同, 这里不终止子进程: handler 从第三个参数拿到
     * ucontext, 把 PC 往前挪一条指令, 再把故障 load 的目标寄存器
     * 写成哨兵值。SIGRETURN 恢复现场后, 子进程从下一条指令继续,
     * 就像那次访存"成功"了一样。
     */
    child = usys_fork();
    if (child == 0) {
        volatile u32 *bad = (volatile u32 *)(uintptr_t)0x00100000u;
        u32 v;

        usys_sigaction_ex(SIGSEGV, (void (*)(int))sig_handler_fix,
                          sig_tramp, SA_SIGINFO, 0);
        v = bad[0];             /* ← Data Abort, handler 改 ucontext */
        usys_exit((v == 0x5EC0DEADu) ? 43 : 1);
    }
    if (child < 0) { SAY(msg_sv8); usys_exit(0); }
    code = 0;
    usys_wait(child, &code);
    if (code == 43) SAY(msg_sv9); else SAY(msg_sv10);

    usys_exit(0);
}

/* =========================== 进程组演示 (v0.7 阶段14) =========================== */

static const char msg_pg1[] USER_RODATA =
    "[user] u_pgrp  : two children, each in its own process group\n";
static const char msg_pg2[] USER_RODATA =
    "[user] u_pgrp  : getpgid agrees with the group ids\n";
static const char msg_pg3[] USER_RODATA =
    "[user] u_pgrp  : killpg hit only the target group (child A exited 42)\n";
static const char msg_pg4[] USER_RODATA =
    "[user] u_pgrp  : child B in its own group was not signalled (exited 0)\n";
static const char msg_pg5[] USER_RODATA =
    "[user] u_pgrp  : unknown pgid -> ESRCH for getpgid and killpg\n";
static const char msg_pg6[] USER_RODATA =
    "[user] u_pgrp  : killpg SIGKILL terminated the whole group (-9)\n";
static const char msg_pg7[] USER_RODATA =
    "[user] u_pgrp  : fork FAILED\n";
static const char msg_pg8[] USER_RODATA =
    "[user] u_pgrp  : process-group check FAILED\n";

#define PGRP_SEM 1

/* 收到 SIGUSR1 就在自己的数据页上记一笔 */
static void USER_TEXT pgrp_handler(int sig)
{
    volatile u32 *p = (volatile u32 *)(uintptr_t)USER_DATA_VADDR;

    (void)sig;
    p[0] += 1;
}

/**
 * 进程组: 两个子进程各自 setpgid(0, 0) 成为独立组, 父进程只对
 * 第一个组 killpg(SIGUSR1), 验证第二个组收不到。再用 SIGKILL
 * 整组杀掉, 父进程 wait 到 -9。
 *
 * 同步用信号量 1: 子进程装好 handler 才 post, 父进程等两份再发,
 * 避免信号在 handler 安装之前到达 (默认动作会直接杀掉子进程)。
 */
static void USER_TEXT u_pgrp(void)
{
    s32 c1, c2, c3;
    s32 code, r, got;
    u32 i;

    SAY(msg_pg1);

    c1 = usys_fork();
    if (c1 == 0) {
        volatile u32 *q = (volatile u32 *)(uintptr_t)USER_DATA_VADDR;

        q[0] = 0;
        if (usys_sigaction(SIGUSR1, pgrp_handler, sig_tramp) < 0) {
            usys_exit(1);
        }
        usys_setpgid(0, 0);
        usys_sem_post(PGRP_SEM);
        for (i = 0; i < 6000 && q[0] == 0; i++) {
            usys_yield();
        }
        usys_exit(q[0] ? 42 : 0);
    }
    if (c1 < 0) { SAY(msg_pg7); usys_exit(0); }

    c2 = usys_fork();
    if (c2 == 0) {
        volatile u32 *q = (volatile u32 *)(uintptr_t)USER_DATA_VADDR;

        q[0] = 0;
        if (usys_sigaction(SIGUSR1, pgrp_handler, sig_tramp) < 0) {
            usys_exit(1);
        }
        usys_setpgid(0, 0);
        usys_sem_post(PGRP_SEM);
        for (i = 0; i < 6000 && q[0] == 0; i++) {
            usys_yield();
        }
        usys_exit(q[0] ? 42 : 0);
    }
    if (c2 < 0) { SAY(msg_pg7); usys_exit(0); }

    /* 等两个孩子都装好 handler */
    usys_sem_wait(PGRP_SEM);
    usys_sem_wait(PGRP_SEM);

    /* 父进程再明确设一次 (幂等), 确认自己不在任何一组里 */
    usys_setpgid(c1, c1);
    usys_setpgid(c2, c2);
    if (usys_getpgid(c1) == c1 && usys_getpgid(c2) == c2 &&
        usys_getpgid(0) != c1 && usys_getpgid(0) != c2) {
        SAY(msg_pg2);
    } else {
        SAY(msg_pg8);
    }

    /* 只发第一个组: A 收到并退出 42, B 超时退出 0 */
    r = usys_killpg(c1, SIGUSR1);
    code = 0;
    got = usys_wait(c1, &code);
    if (r == 0 && got == c1 && code == 42) {
        SAY(msg_pg3);
    } else {
        SAY(msg_pg8);
    }

    code = 0;
    got = usys_wait(c2, &code);
    if (got == c2 && code == 0) {
        SAY(msg_pg4);
    } else {
        SAY(msg_pg8);
    }

    /* 不存在的组 */
    if (usys_getpgid(100000) == -ESRCH &&
        usys_killpg(9999, SIGUSR1) == -ESRCH) {
        SAY(msg_pg5);
    } else {
        SAY(msg_pg8);
    }

    /* 默认动作: 整组 SIGKILL */
    c3 = usys_fork();
    if (c3 == 0) {
        usys_setpgid(0, 0);
        usys_sem_post(PGRP_SEM);
        while (1) {
            usys_yield();
        }
        usys_exit(0);
    }
    if (c3 < 0) { SAY(msg_pg7); usys_exit(0); }

    usys_sem_wait(PGRP_SEM);
    r = usys_killpg(c3, SIGKILL);
    code = 0;
    got = usys_wait(c3, &code);
    if (r == 0 && got == c3 && code == -9) {
        SAY(msg_pg6);
    } else {
        SAY(msg_pg8);
    }

    usys_exit(0);
}

/* =========================== 会话与作业控制演示 (v0.7 阶段16) =========================== */

#define SESS_SEM_A 6
#define SESS_SEM_C 7

static const char msg_se1[] USER_RODATA =
    "[user] u_session: group leader cannot setsid — EPERM OK\n";
static const char msg_se2[] USER_RODATA =
    "[user] u_session: child setsid() made a new session, fork inherits sid/pgid — OK\n";
static const char msg_se3[] USER_RODATA =
    "[user] u_session: SIGTSTP (default stop) froze both jobs — OK\n";
static const char msg_se4[] USER_RODATA =
    "[user] u_session: SIGTSTP is catchable, handler ran — OK\n";
static const char msg_se5[] USER_RODATA =
    "[user] u_session: SIGCONT to one member resumed the whole group — OK\n";
static const char msg_se6[] USER_RODATA =
    "[user] u_session: session/job-control test FAILED\n";
static const char msg_se7[] USER_RODATA =
    "[user] u_session: fork FAILED\n";

/** SIGTSTP 可以捕获: handler 给信号量加一, 父进程据此判断它跑过 */
static void USER_TEXT sess_tstp_handler(int sig)
{
    (void)sig;
    usys_sem_post(SESS_SEM_A);
}

/**
 * 会话与作业控制演示。
 *
 *   1. 会话: 自己创建的进程已经是组长, setsid 必须失败; fork 出来的
 *      子进程不是组长, setsid 成功并成为新会话首进程, 它 fork 的
 *      孙子进程继承 sid/pgid
 *   2. 默认停止: 两个同组子进程收到 SIGTSTP, 心跳计数冻结
 *   3. 整组恢复: 只给其中一个发 SIGCONT, 同组两个都恢复
 *   4. 可捕获: 装了 handler 的进程收到 SIGTSTP 不停止, handler 执行
 */
static void USER_TEXT u_session(void)
{
    s32 sid, pgid, d, e, a, c, b;
    s32 code, r;
    s32 base6, base7, v1a, v1c, v2a, v2c;
    u32 i;

    /* ---------- 1. 会话 ---------- */
    sid  = usys_getsid(0);
    pgid = usys_getpgid(0);
    if (sid == usys_getpid() && pgid == sid && usys_setsid() == -EPERM) {
        SAY(msg_se1);
    } else {
        SAY(msg_se6);
    }

    d = usys_fork();
    if (d == 0) {
        s32 ns   = usys_setsid();     /* 子进程不是组长 → 成功 */
        s32 psid = usys_getpid();

        e = usys_fork();
        if (e == 0) {
            /* 孙子进程继承新会话: sid 和 pgid 都是 d 的 pid */
            s32 gs = usys_getsid(0);
            s32 gp = usys_getpgid(0);
            usys_exit((gs == psid && gp == psid) ? 33 : 1);
        }
        code = 0;
        usys_wait(e, &code);
        usys_exit((ns == psid && usys_getsid(0) == psid && code == 33)
                      ? 44 : 2);
    }
    if (d < 0) {
        SAY(msg_se7);
        usys_exit(0);
    }

    /* 等子进程真正调用 setsid (fork 之后它还没跑) */
    for (i = 0; i < 20000 && usys_getsid(d) != d; i++) {
        usys_yield();
    }
    r = usys_getsid(d);
    code = 0;
    usys_wait(d, &code);
    if (r == d && code == 44 && usys_getsid(0) == sid) {
        SAY(msg_se2);
    } else {
        SAY(msg_se6);
        say_hex(msg_empty, (u32)r, msg_nl);
        say_hex(msg_empty, (u32)d, msg_nl);
        say_hex(msg_empty, (u32)code, msg_nl);
        say_hex(msg_empty, (u32)usys_getsid(0), msg_nl);
        say_hex(msg_empty, (u32)sid, msg_nl);
    }

    /* ---------- 2/3. SIGTSTP 默认停止 + SIGCONT 整组恢复 ---------- */
    base6 = usys_sem_value(SESS_SEM_A);
    base7 = usys_sem_value(SESS_SEM_C);

    a = usys_fork();
    if (a == 0) {
        /* 父进程会把组号设好, 这里只打心跳 */
        while (1) {
            usys_sem_post(SESS_SEM_A);
            usys_yield();
        }
        usys_exit(0);
    }
    if (a < 0) {
        SAY(msg_se7);
        usys_exit(0);
    }

    c = usys_fork();
    if (c == 0) {
        /* 等父进程把本进程放进 A 的组 */
        while (usys_getpgid(0) != a) {
            usys_yield();
        }
        while (1) {
            usys_sem_post(SESS_SEM_C);
            usys_yield();
        }
        usys_exit(0);
    }
    if (c < 0) {
        SAY(msg_se7);
        usys_exit(0);
    }

    /*
     * 由父进程一次性把两个子进程的组号定下来。不能让 A 自己
     * setpgid(0,0) 后再由父进程去加 C —— fork 之后 A 不一定已经
     * 跑过那一行, pgid_exists(A) 可能还查不到, C 就加不进去。
     */
    usys_setpgid(a, a);
    usys_setpgid(c, a);

    /* 等两个心跳都跑起来 */
    for (i = 0; i < 20000 &&
                (usys_sem_value(SESS_SEM_A) < base6 + 20 ||
                 usys_sem_value(SESS_SEM_C) < base7 + 20); i++) {
        usys_yield();
    }

    usys_kill(a, SIGTSTP);
    usys_kill(c, SIGTSTP);
    for (i = 0; i < 50; i++) {        /* 让默认停止生效 */
        usys_yield();
    }
    v1a = usys_sem_value(SESS_SEM_A);
    v1c = usys_sem_value(SESS_SEM_C);

    for (i = 0; i < 300; i++) {
        usys_yield();
    }
    v2a = usys_sem_value(SESS_SEM_A);
    v2c = usys_sem_value(SESS_SEM_C);

    /* 只给 A 发 SIGCONT, C 也在同一组, 应该一起醒 */
    usys_kill(a, SIGCONT);
    for (i = 0; i < 20000 &&
                (usys_sem_value(SESS_SEM_A) < v2a + 20 ||
                 usys_sem_value(SESS_SEM_C) < v2c + 20); i++) {
        usys_yield();
    }

    if (v1a == v2a && v1c == v2c) {
        SAY(msg_se3);
    } else {
        SAY(msg_se6);
    }
    if (usys_sem_value(SESS_SEM_A) >= v2a + 20 &&
        usys_sem_value(SESS_SEM_C) >= v2c + 20) {
        SAY(msg_se5);
    } else {
        SAY(msg_se6);
        say_hex(msg_empty, (u32)v2a, msg_nl);
        say_hex(msg_empty, (u32)usys_sem_value(SESS_SEM_A), msg_nl);
        say_hex(msg_empty, (u32)v2c, msg_nl);
        say_hex(msg_empty, (u32)usys_sem_value(SESS_SEM_C), msg_nl);
    }

    usys_kill(a, SIGKILL);
    usys_kill(c, SIGKILL);
    usys_wait(a, &code);
    usys_wait(c, &code);

    /* ---------- 4. SIGTSTP 可捕获 ---------- */
    base6 = usys_sem_value(SESS_SEM_A);
    b = usys_fork();
    if (b == 0) {
        if (usys_sigaction(SIGTSTP, (void (*)(int))sess_tstp_handler,
                           sig_tramp) < 0) {
            usys_exit(1);
        }
        while (1) {
            usys_yield();
        }
        usys_exit(0);
    }
    if (b < 0) {
        SAY(msg_se7);
        usys_exit(0);
    }

    usys_kill(b, SIGTSTP);
    /*
     * 等待 handler 真正执行。只数固定的 yield 次数不够: 投递发生在
     * 子进程从 SVC 返回用户态之前, 父进程可能抢在 handler 函数体
     * 之前就把次数耗完。这里轮询信号量, 只有 handler 里的 sem_post
     * 能让它增加。
     */
    for (i = 0; i < 20000 && usys_sem_value(SESS_SEM_A) == base6; i++) {
        usys_yield();
    }
    if (usys_sem_value(SESS_SEM_A) > base6) {
        SAY(msg_se4);                 /* handler 跑了, 没有按默认动作停止 */
    } else {
        SAY(msg_se6);
        say_hex(msg_empty, (u32)base6, msg_nl);
        say_hex(msg_empty, (u32)usys_sem_value(SESS_SEM_A), msg_nl);
    }

    usys_kill(b, SIGKILL);
    usys_wait(b, &code);

    usys_exit(0);
}

/**
 * 两种非法指针:
 *   1. 内核地址 0x00100000 —— 范围检查就该拒掉
 *   2. 用户范围但没映射的 0x08200000 —— 只有走页表才能发现
 */
static void USER_TEXT u_badptr(void)
{
    s32 ret;

    SAY(msg_bad1);
    ret = usys_write((const char *)0x00100000u, 16);
    if (ret < 0) {
        SAY(msg_bad2);
    } else {
        SAY(msg_bad3);
    }

    SAY(msg_bad4);
    ret = usys_write((const char *)0x08200000u, 16);
    if (ret < 0) {
        SAY(msg_bad5);
    } else {
        SAY(msg_bad6);
    }

    usys_exit(0);
}

/**
 * 地址空间隔离验证 (A 侧)
 *
 * 往自己虚拟地址 0x08100000 写一个标记, 通知 B 也写同一个虚拟地址,
 * 等 B 跑完再读回来。如果两个任务共享物理页, 这里读到的是 B 的值。
 */
static void USER_TEXT u_iso_a(void)
{
    volatile u32 *slot = (volatile u32 *)(uintptr_t)USER_DATA_VADDR;

    SAY(msg_isa1);
    say_hex(msg_isa_ttbr, usys_ttbr0(), msg_nl);
    *slot = 0xA1A1A1A1u;

    usys_sem_post(1);       /* 通知 B: 可以写了 */
    usys_sem_wait(2);       /* 等 B 写完 */

    if (*slot == 0xA1A1A1A1u) {
        SAY(msg_isa2);
    } else {
        SAY(msg_isa3);
    }

    usys_exit(0);
}

/**
 * 地址空间隔离验证 (B 侧)
 */
static void USER_TEXT u_iso_b(void)
{
    volatile u32 *slot = (volatile u32 *)(uintptr_t)USER_DATA_VADDR;

    usys_sem_wait(1);       /* 等 A 先写 */
    SAY(msg_isb1);
    say_hex(msg_isb_ttbr, usys_ttbr0(), msg_nl);
    *slot = 0xB2B2B2B2u;
    usys_sem_post(2);       /* 告诉 A: 写完了 */

    if (*slot == 0xB2B2B2B2u) {
        SAY(msg_isb2);
    } else {
        SAY(msg_isb3);
    }

    usys_exit(0);
}

/**
 * 递归函数, 每层在栈上占约 2KB。
 *
 * 用来演示"栈页是按需分配的": 调 4 层只碰几页, 内核就只给这几页
 * 分配页框, 剩下的 1000 多 KB 虚拟栈一个物理页都不占。
 */
static u32 USER_TEXT touch_stack(u32 depth)
{
    volatile u8 page[1900];
    u32 i;

    page[0] = (u8)depth;
    for (i = 0; i < sizeof(page); i += 64) {
        page[i] = (u8)(depth + i);
    }

    if (depth > 0) {
        return touch_stack(depth - 1) + page[0];
    }
    return page[sizeof(page) - 1];
}

/**
 * 按需分页演示。
 *
 * 三条路径:
 *   1. 用户自己写未映射的数据页 → Data Abort → vm_fault → 重试指令
 *   2. 递归压栈 → 每跨一页触发一次缺页
 *   3. 把统计缓冲区放在一页从没碰过的栈上, 由内核 copy_to_user
 *      代为补页 (vm_touch), 这条路径不经过 Data Abort
 */
static void USER_TEXT u_demand(void)
{
    volatile u32 *slot = (volatile u32 *)(uintptr_t)USER_DATA_VADDR;
    vm_stats_t *out = (vm_stats_t *)(uintptr_t)0x08180000u;   /* 高处栈页, 从没碰过 */
    u32 sum;
    s32 ret;

    SAY(msg_dm1);
    *slot = 0x1234ABCDu;        /* ← 第一次访问, 缺页 */
    sum = *slot;

    SAY(msg_dm2);
    sum += touch_stack(8);      /* ← 每跨一页缺一次 (8 层约 16KB) */
    if (sum == 0xFFFFFFFFu) {   /* 防止优化掉上面的读 */
        SAY(msg_dm_er);
    }

    SAY(msg_dm3);
    ret = usys_vm_stats(out);   /* 内核往未映射页写 → vm_touch 补页 */
    if (ret == 0) {
        say_hex(msg_dm_f,  out->faults,       msg_nl);
        say_hex(msg_dm_p,  out->pages,        msg_nl);
        say_hex(msg_dm_ff, out->frames_free,  msg_nl);
        say_hex(msg_dm_ft, out->frames_total, msg_nl);
    } else {
        SAY(msg_dm_er);
    }

    usys_exit(0);
}

/**
 * 栈溢出: 直接写保护页。
 *
 * 保护页 (L2[1]) 永远不映射, vm_fault 会明确拒绝, 内核打印
 * "stack overflow" 后杀掉本任务 —— 数据页不会被栈悄悄覆盖。
 */
static void USER_TEXT u_overflow(void)
{
    volatile u32 *guard = (volatile u32 *)(uintptr_t)USER_GUARD_VADDR;

    SAY(msg_of1);
    *guard = 0xDEADBEEFu;       /* ← Data Abort, 保护页拒绝映射 */
    SAY(msg_of2);
    usys_exit(0);
}

/**
 * 页面换出演示 (v0.6 阶段7)。
 *
 * 先问内核还有多少空闲页框, 然后故意多碰 8 页:
 *   - 前 N 页直接拿页框;
 *   - 页框用完之后, 每碰一页就先把本任务的一页换出到 swap 区,
 *     腾出页框, 再把新页映射进来;
 *   - 第二遍按顺序读回来, 被换出的页会缺页 → 从 swap 读回,
 *     同时可能又把别的页换出去。
 *
 * 最后读一遍校验和, 确认换出/换入没有丢数据。
 */
static void USER_TEXT u_swap(void)
{
    volatile u32 *base = (volatile u32 *)(uintptr_t)0x081F0000u;
    vm_stats_t st;
    u32 target;
    u32 i;
    u32 expect;
    u32 ok = 1;

    if (usys_vm_stats(&st) != 0) {
        SAY(msg_sw_err);
        usys_exit(0);
    }

    /*
     * 空闲页框 + 8: 保证至少触发 8 次换出, 又不超过 swap 区容量。
     * 上限 72 页, 留在栈区虚拟地址范围内 (0x08102000 以上)。
     */
    target = st.frames_free + 8u;
    if (target > 72u) {
        target = 72u;
    }
    if (target < 32u) {
        target = 32u;
    }

    SAY(msg_sw1);
    say_hex(msg_empty, target, msg_nl);

    /* 第一遍: 每页写一个带页号的标记, 页间相隔 4KB */
    for (i = 0; i < target; i++) {
        base[-(i * 1024u)] = 0xA5000000u | (i & 0xFFFFu);
    }

    SAY(msg_sw2);

    /* 第二遍: 读回来。换出的页在这里触发 swap-in */
    for (i = 0; i < target; i++) {
        expect = 0xA5000000u | (i & 0xFFFFu);
        if (base[-(i * 1024u)] != expect) {
            ok = 0;
        }
    }

    if (ok) {
        SAY(msg_sw3);
    } else {
        SAY(msg_sw4);
    }

    if (usys_vm_stats(&st) == 0) {
        say_hex(msg_sw5, st.faults,     msg_nl);
        say_hex(msg_sw6, st.pages,      msg_nl);
        say_hex(msg_sw7, st.frames_free, msg_nl);
        say_hex(msg_sw8, (st.swap_out << 16) | (st.swap_in & 0xFFFFu), msg_nl);
        say_hex(msg_sw9, (st.swap_used << 16) | (st.swap_total & 0xFFFFu), msg_nl);
    } else {
        SAY(msg_sw_err);
    }

    usys_exit(0);
}

/* =========================== fork + COW 演示 (v0.6 阶段8) =========================== */

static const char msg_fk1[] USER_RODATA = "[user] u_fork  : before fork, data page = ";
static const char msg_fk2[] USER_RODATA = "[user] u_fork  : fork() returned child pid = ";
static const char msg_fk3[] USER_RODATA = "[user] u_fork  : after child wrote, parent reads ";
static const char msg_fk4[] USER_RODATA = "[user] u_fork  : parent value CHANGED — COW FAILED!\n";
static const char msg_fk5[] USER_RODATA = "[user] u_fork_c: inherited value = ";
static const char msg_fk6[] USER_RODATA = "[user] u_fork_c: inherited value WRONG — fork FAILED!\n";
static const char msg_fk7[] USER_RODATA = "[user] u_fork_c: wrote 0x22222222 to my own copy\n";
static const char msg_fk8[] USER_RODATA = "[user] u_fork_c: pages copied since fork = ";
static const char msg_fk9[] USER_RODATA = "[user] u_fork  : pages copied since fork = ";
static const char msg_fk10[] USER_RODATA = "[user] u_fork  : fork() FAILED\n";

/**
 * fork + 写时复制演示。
 *
 *   父进程: 往数据页写 0x11111111 → fork → 等子进程退出 → 读回
 *   子进程: 读到 0x11111111 → 改成 0x22222222 → 退出
 *
 * 父子页表在 fork 后指向同一个物理帧, 且都是用户只读。子进程写
 * 数据页和栈页时触发 permission fault, vm_fault 复制一份私有副本。
 * 父进程最后仍应读到 0x11111111。
 */
static void USER_TEXT u_fork(void)
{
    volatile u32 *slot = (volatile u32 *)(uintptr_t)USER_DATA_VADDR;
    vm_stats_t st;
    const u32 magic = 0x11111111u;
    s32 child;

    *slot = magic;
    SAY(msg_fk1);
    say_hex(msg_empty, magic, msg_nl);

    child = usys_fork();

    if (child == 0) {
        /* ===== 子进程 ===== */
        SAY(msg_fk5);
        say_hex(msg_empty, *slot, msg_nl);
        if (*slot != magic) {
            SAY(msg_fk6);
        }

        *slot = 0x22222222u;        /* ← 第一次写: COW 复制 */
        SAY(msg_fk7);

        if (usys_vm_stats(&st) == 0) {
            say_hex(msg_fk8, st.cow, msg_nl);
        }

        usys_sem_post(3);           /* 告诉父进程: 我改完退出了 */
        usys_exit(0);
    }

    if (child < 0) {
        SAY(msg_fk10);
        usys_exit(0);
    }

    /* ===== 父进程 ===== */
    SAY(msg_fk2);
    say_hex(msg_empty, (u32)child, msg_nl);

    usys_sem_wait(3);               /* 等子进程写完并退出 */

    SAY(msg_fk3);
    say_hex(msg_empty, *slot, msg_nl);
    if (*slot != magic) {
        SAY(msg_fk4);
    }

    if (usys_vm_stats(&st) == 0) {
        say_hex(msg_fk9, st.cow, msg_nl);
    }

    usys_exit(0);
}

/* =========================== exec 演示 (v0.6 阶段9) =========================== */

static const char msg_ex1[] USER_RODATA = "[user] u_exec  : before exec, data page = ";
static const char msg_ex2[] USER_RODATA = "[user] u_exec  : exec -> u_exec_new (private pages reset)\n";
static const char msg_ex3[] USER_RODATA = "[user] u_exec2 : after exec, data page = ";
static const char msg_ex4[] USER_RODATA = "[user] u_exec2 : value is 0, old address space is gone\n";
static const char msg_ex5[] USER_RODATA = "[user] u_exec2 : old value survived — exec FAILED\n";
static const char msg_ex6[] USER_RODATA = "[user] u_exec2 : writing 0x33333333 to the new data page\n";
static const char msg_ex7[] USER_RODATA = "[user] u_exec  : exec returned error ";

/**
 * exec 之后的新入口。
 *
 * 这个函数和 u_exec 在同一段用户代码里, 但它被调用时地址空间已经
 * 重置过: 数据页是新的（全 0）, 用户栈也是新的。所以这里读到的
 * 数据页必须是 0, 不是 u_exec 写进去的 0xAAAAAAAA。
 */
static void USER_TEXT u_exec_new(void)
{
    volatile u32 *slot = (volatile u32 *)(uintptr_t)USER_DATA_VADDR;

    SAY(msg_ex3);
    say_hex(msg_empty, *slot, msg_nl);

    if (*slot == 0u) {
        SAY(msg_ex4);
    } else {
        SAY(msg_ex5);
    }

    SAY(msg_ex6);
    *slot = 0x33333333u;

    usys_exit(0);
}

static void USER_TEXT u_exec(void)
{
    volatile u32 *slot = (volatile u32 *)(uintptr_t)USER_DATA_VADDR;
    s32 rc;

    *slot = 0xAAAAAAAAu;
    SAY(msg_ex1);
    say_hex(msg_empty, *slot, msg_nl);

    SAY(msg_ex2);
    rc = usys_exec((u32)(uintptr_t)u_exec_new);

    /* 成功时不会返回到这里; 返回了就说明 exec 失败 */
    SAY(msg_ex7);
    say_hex(msg_empty, (u32)rc, msg_nl);
    usys_exit(0);
}

/* =========================== ELF 加载演示 (v0.6 阶段11) =========================== */

static const char path_hello[] USER_RODATA = "/hello.elf";
static const char path_missing[] USER_RODATA = "/missing.elf";
static const char msg_elf0[] USER_RODATA = "[user] u_elf   : exec_elf(/missing.elf) should fail, old image stays alive\n";
static const char msg_elf1[] USER_RODATA = "[user] u_elf   : exec_elf(/hello.elf) — real ELF from RAM disk\n";
static const char msg_elf2[] USER_RODATA = "[user] u_elf   : exec_elf returned error ";
static const char msg_elf3[] USER_RODATA = "[user] u_elf   : (the loaded image exits itself, we should not be here)\n";
static const char msg_elf4[] USER_RODATA = "[user] u_elf   : child execs /hello.elf first (cold), parent waits then re-execs\n";
static const char msg_elf5[] USER_RODATA = "[user] u_elf   : fork failed ";
static const char msg_pc0[]  USER_RODATA = "[user] u_elf   : second exec of /hello.elf — text pages should hit the page cache\n";

/**
 * 从 RAM 盘加载独立编译的 /hello.elf。
 *
 * 这个任务本身的代码在共享的 .user_text 里; 加载成功后, 用户态
 * PC 会跳到 0x09000000, 执行的是另一个编译器单元链接出来的镜像。
 * 成功时 exec_elf 不返回, 所以后面的错误处理只有失败路径会走到。
 */
static void USER_TEXT u_elf(void)
{
    s32 rc;
    s32 pid;
    s32 status = 0;

    SAY(msg_elf0);
    rc = usys_exec_elf(path_missing);
    if (rc < 0) {
        SAY(msg_elf2);
        say_hex(msg_empty, (u32)rc, msg_nl);
    }

    /*
     * 阶段13: 分两次执行同一个文件。
     *
     *   子进程先 exec: 缺页时按页读文件, 只读代码页填进页缓存
     *   父进程 wait 到子进程退出, 再 exec 一次: 代码页直接命中缓存
     *
     * 第二次执行和第一次之间隔着一整个进程的生命周期, 缓存里的页
     * 仍然在 —— 这就是 page cache 和"进程私有页"的区别。
     */
    SAY(msg_elf4);
    pid = usys_fork();
    if (pid == 0) {
        SAY(msg_elf1);
        rc = usys_exec_elf(path_hello);

        SAY(msg_elf2);
        say_hex(msg_empty, (u32)rc, msg_nl);
        SAY(msg_elf3);
        usys_exit(0);
    }

    if (pid < 0) {
        SAY(msg_elf5);
        say_hex(msg_empty, (u32)pid, msg_nl);
        usys_exit(0);
    }

    usys_wait(pid, &status);

    SAY(msg_pc0);
    rc = usys_exec_elf(path_hello);

    SAY(msg_elf2);
    say_hex(msg_empty, (u32)rc, msg_nl);
    SAY(msg_elf3);
    usys_exit(0);
}

/* =========================== wait / 僵尸进程演示 (v0.6 阶段10) =========================== */

static const char msg_wt1[] USER_RODATA = "[user] u_wait  : child A exiting with code 7\n";
static const char msg_wt2[] USER_RODATA = "[user] u_wait  : parent blocks in wait(A) ...\n";
static const char msg_wt3[] USER_RODATA = "[user] u_wait  : wait returned pid = ";
static const char msg_wt4[] USER_RODATA = "[user] u_wait  : exit code = ";
static const char msg_wt5[] USER_RODATA = "[user] u_wait  : WRONG result — wait/exit status FAILED\n";
static const char msg_wt6[] USER_RODATA = "[user] u_wait  : child B exiting with code 9\n";
static const char msg_wt7[] USER_RODATA = "[user] u_wait  : B already exited; wait(0) finds a zombie\n";
static const char msg_wt8[] USER_RODATA = "[user] u_wait  : reaped pid = ";
static const char msg_wt9[] USER_RODATA = "[user] u_wait  : fork FAILED\n";

/**
 * 僵尸进程 + wait 演示。
 *
 *   子进程 A: 退出码 7。父进程紧接着 wait, 先阻塞, A 退出时被唤醒,
 *             此时 TCB 还在 (僵尸), wait 取走退出码后释放。
 *   子进程 B: 退出码 9。父进程先 yield 让 B 跑完, B 变成僵尸挂在
 *             那里; 父进程再 wait(0) 直接收尸。
 *
 * 两种路径覆盖了 wait 的两个分支: 阻塞等活的子进程, 以及回收已经
 * 退出的僵尸。
 */
static void USER_TEXT u_wait(void)
{
    s32 child;
    s32 r;
    s32 code;

    /* ---- 子进程 A: 父进程先 wait, 走阻塞唤醒 ---- */
    child = usys_fork();

    if (child == 0) {
        SAY(msg_wt1);
        usys_exit(7);
    }
    if (child < 0) {
        SAY(msg_wt9);
        usys_exit(0);
    }

    SAY(msg_wt2);
    code = -1;
    r = usys_wait(child, &code);

    SAY(msg_wt3);
    say_hex(msg_empty, (u32)r, msg_nl);
    SAY(msg_wt4);
    say_hex(msg_empty, (u32)code, msg_nl);
    if (r != child || code != 7) {
        SAY(msg_wt5);
    }

    /* ---- 子进程 B: 先退出变僵尸, 父进程再来收 ---- */
    child = usys_fork();

    if (child == 0) {
        SAY(msg_wt6);
        usys_exit(9);
    }
    if (child < 0) {
        SAY(msg_wt9);
        usys_exit(0);
    }

    usys_yield();              /* 让 B 先跑完退出 */

    SAY(msg_wt7);
    code = -1;
    r = usys_wait(0, &code);   /* 0 = 任意子进程 */

    SAY(msg_wt8);
    say_hex(msg_empty, (u32)r, msg_nl);
    SAY(msg_wt4);
    say_hex(msg_empty, (u32)code, msg_nl);
    if (code != 9) {
        SAY(msg_wt5);
    }

    usys_exit(0);
}

/* =========================== 信号演示 (v0.7 阶段2) =========================== */

static const char msg_sg1[] USER_RODATA =
    "[user] u_signal: install SIGUSR1 handler, then fork a sender\n";
static const char msg_sg2[] USER_RODATA =
    "[user] u_signal: handler ran, sig = ";
static const char msg_sg3[] USER_RODATA =
    "[user] u_signal: sigreturn restored the interrupted flow\n";
static const char msg_sg4[] USER_RODATA =
    "[user] u_signal: sender child reaped (exit 0)\n";
static const char msg_sg5[] USER_RODATA =
    "[user] u_signal: child without handler terminated with -12 (-SIGUSR2)\n";
static const char msg_sg6[] USER_RODATA =
    "[user] u_signal: WRONG result — signal delivery FAILED\n";
static const char msg_sg7[] USER_RODATA =
    "[user] u_signal: fork FAILED\n";
static const char msg_sg8[] USER_RODATA =
    "[user] u_signal: sigaction FAILED\n";

/* v0.7 阶段3: 屏蔽字 + 阻塞唤醒 */
static const char msg_sk1[] USER_RODATA =
    "[user] u_signal: block SIGUSR1, then send it to self\n";
static const char msg_sk2[] USER_RODATA =
    "[user] u_signal: handler did not run while blocked — mask OK\n";
static const char msg_sk3[] USER_RODATA =
    "[user] u_signal: unblock — the pending signal should fire now\n";
static const char msg_sk4[] USER_RODATA =
    "[user] u_signal: handler ran after unblock — sigprocmask OK\n";
static const char msg_sk5[] USER_RODATA =
    "[user] u_signal: block in sem_wait(0), child will signal us\n";
static const char msg_sk6[] USER_RODATA =
    "[user] u_signal: sem_wait returned -EINTR — blocked wakeup OK\n";
static const char msg_sk7[] USER_RODATA =
    "[user] u_signal: sem_wait was NOT interrupted — FAILED\n";
static const char msg_sk8[] USER_RODATA =
    "[user] u_signal: blocked signal leaked through — FAILED\n";

static const char msg_rt1[] USER_RODATA =
    "[user] u_signal: block SIGRTMIN, queue it 3 times\n";
static const char msg_rt2[] USER_RODATA =
    "[user] u_signal: RT signal stayed pending while blocked — mask OK\n";
static const char msg_rt3[] USER_RODATA =
    "[user] u_signal: handler ran 3 times after unblock — queue OK\n";
static const char msg_rt_bad[] USER_RODATA =
    "[user] u_signal: RT queue FAILED\n";
static const char msg_prio_ok[] USER_RODATA =
    "[user] u_signal: RT delivered before the lower-numbered USR1 — priority OK\n";
static const char msg_prio_bad[] USER_RODATA =
    "[user] u_signal: signal priority FAILED\n";
static const char msg_ign1[] USER_RODATA =
    "[user] u_signal: SIG_IGN on SIGUSR2, then kill self\n";
static const char msg_ign2[] USER_RODATA =
    "[user] u_signal: still alive — SIG_IGN dropped the signal\n";

/* v0.7 阶段5: 信号值 (sigqueue) */
static const char msg_q1[] USER_RODATA =
    "[user] u_signal: queue SIGUSR2 twice while blocked (1111 then 2222)\n";
static const char msg_q2[] USER_RODATA =
    "[user] u_signal: normal signal merged, first value kept — value OK\n";
static const char msg_q3[] USER_RODATA =
    "[user] u_signal: queue SIGRTMAX 3 times (C1 C2 C3)\n";
static const char msg_q4[] USER_RODATA =
    "[user] u_signal: RT values delivered in FIFO order — queue OK\n";
static const char msg_q5[] USER_RODATA =
    "[user] u_signal: sigqueue 0x42 to a forked child, it exits with that value\n";
static const char msg_q6[] USER_RODATA =
    "[user] u_signal: cross-task value delivered — sigqueue OK\n";
static const char msg_qbad[] USER_RODATA =
    "[user] u_signal: signal value test FAILED\n";

/* v0.7 阶段6: SA_NODEFER + sa_mask */
static const char msg_sa1[] USER_RODATA =
    "[user] u_signal: queue 3 RT signals, default handler mask\n";
static const char msg_sa2[] USER_RODATA =
    "[user] u_signal: handler never nested — auto-block OK\n";
static const char msg_sa3[] USER_RODATA =
    "[user] u_signal: reinstall with SA_NODEFER, nest 3 levels\n";
static const char msg_sa4[] USER_RODATA =
    "[user] u_signal: handler nested inside itself — SA_NODEFER OK\n";
static const char msg_sa5[] USER_RODATA =
    "[user] u_signal: install SIGUSR1 with sa_mask = SIGUSR2\n";
static const char msg_sa6[] USER_RODATA =
    "[user] u_signal: SIGUSR2 waited for the USR1 handler — sa_mask OK\n";
static const char msg_sabad[] USER_RODATA =
    "[user] u_signal: SA_NODEFER / sa_mask test FAILED\n";

/* v0.7 阶段8: siginfo / 队列满 / SA_RESETHAND */
static const char msg_in1[] USER_RODATA =
    "[user] u_signal: install SIGUSR1 with SA_SIGINFO, fork a sender\n";
static const char msg_in2[] USER_RODATA =
    "[user] u_signal: kill: si_pid = child, si_code = SI_USER, value 0 — OK\n";
static const char msg_in3[] USER_RODATA =
    "[user] u_signal: sigqueue self, expect SI_QUEUE and value 0x77\n";
static const char msg_in4[] USER_RODATA =
    "[user] u_signal: sigqueue: si_pid = self, si_code = SI_QUEUE — OK\n";
static const char msg_in5[] USER_RODATA =
    "[user] u_signal: unknown sa_flags rejected with -EINVAL\n";
static const char msg_inbad[] USER_RODATA =
    "[user] u_signal: siginfo test FAILED\n";
static const char msg_qf1[] USER_RODATA =
    "[user] u_signal: fill the RT queue (8 slots), the 9th must fail\n";
static const char msg_qf2[] USER_RODATA =
    "[user] u_signal: 9th sigqueue returned -EAGAIN, 8 delivered — OK\n";
static const char msg_qfbad[] USER_RODATA =
    "[user] u_signal: RT queue-full test FAILED\n";
static const char msg_rs1[] USER_RODATA =
    "[user] u_signal: SA_RESETHAND: first copy handled, second kills the child\n";
static const char msg_rs2[] USER_RODATA =
    "[user] u_signal: child died with -SIGRTMIN after one handler run — OK\n";
static const char msg_rsbad[] USER_RODATA =
    "[user] u_signal: SA_RESETHAND test FAILED\n";

/*
 * 信号处理函数返回后要执行的一小段代码。
 * 内核在进入 handler 之前把用户态 LR 改成这个地址, 所以 handler
 * 正常 return 就会落到这里, 再发 SVC SIGRETURN 让内核恢复现场。
 *
 * 必须是 naked 函数: SIGRETURN 靠 SP_usr 定位内核压好的信号帧,
 * 跳板只要 push/pop 一下 SP 就偏了。usys_* 声明了 lr clobber 之后,
 * 编译器会在普通函数里 push {lr}, 所以这里用纯汇编。
 */
static void USER_TEXT __attribute__((naked)) sig_tramp(void)
{
    __asm__ volatile (
        "mov r0, #0\n\t"
        "SVC #15\n\t"
        "1:\tB 1b\n\t"
    );
}

static void USER_TEXT sig_handler(int sig)
{
    volatile u32 *seen = (volatile u32 *)(uintptr_t)USER_DATA_VADDR;

    *seen = (u32)sig;
}

/*
 * 阶段4 用的 handler: 记录投递顺序。
 *   p[0] = 已经跑到第几次
 *   p[1..] = 依次收到的信号号
 * 数据页只有 1 页, 这里最多记 4 次就够验证排队和优先级。
 */
static void USER_TEXT sig_handler_rt(int sig)
{
    volatile u32 *p = (volatile u32 *)(uintptr_t)USER_DATA_VADDR;
    u32 i = p[0];

    /* 同 sig_handler_val: 先占槽位, 防止嵌套投递改掉计数 */
    p[0] = i + 1u;
    if (i < 4u) {
        p[1 + i] = (u32)sig;
    }
}

/*
 * 阶段5 的 handler: 记录 (信号号, 值) 对。
 * 内核进入 handler 时 r0 = sig, r1 = value。
 *   p[0]     = 次数
 *   p[1+2i]  = 第 i 次的信号号
 *   p[2+2i]  = 第 i 次的值
 */
static void USER_TEXT sig_handler_val(int sig, u32 val)
{
    volatile u32 *p = (volatile u32 *)(uintptr_t)USER_DATA_VADDR;
    u32 i = p[0];

    /*
     * 先占好槽位再写。处理函数执行期间可能被 tick 打断, 而 MOS
     * 目前不会自动屏蔽"正在处理的这条信号", 于是同一个实时信号
     * 可能在 handler 里再嵌套投递一次。如果先读 p[0] 再分两次用,
     * 嵌套的 handler 会把计数改掉, 外层再按新计数写就越界/覆盖。
     */
    p[0] = i + 1u;
    if (i < 6u) {
        p[1 + 2u * i] = (u32)sig;
        p[2 + 2u * i] = val;
    }
}

/* 收到带值信号后直接以该值退出, 给父进程 wait 验证 */
static void USER_TEXT sig_exit_val(int sig, u32 val)
{
    (void)sig;
    usys_exit((s32)val);
}

/*
 * 阶段6: 记录 handler 的嵌套深度。
 *   p[0] = 当前深度
 *   p[1] = 达到过的最大深度
 *
 * handler 里做一次系统调用, 内核在 SVC 返回用户态之前会检查
 * pending; 如果没有屏蔽当前信号, 第二个信号就在这里嵌套进来。
 */
static void USER_TEXT sig_handler_nest(int sig, u32 val)
{
    volatile u32 *p = (volatile u32 *)(uintptr_t)USER_DATA_VADDR;

    (void)sig;
    (void)val;

    p[0] = p[0] + 1u;
    if (p[0] > p[1]) {
        p[1] = p[0];
    }

    /*
     * SA_NODEFER 测试: 由 handler 自己再排同号信号, 一共三层。
     * 这样后两份一定在前一层 handler 已经进入之后才投递,
     * 深度计数器才量得到嵌套 —— 从外面提前排队的话, 后一份可能
     * 在 handler 第一条指令之前就被 IRQ 投递, 看起来像没嵌套。
     * 三层能跑稳, 也说明阶段6 的深层嵌套跑飞问题已经修掉。
     */
    if (p[3] != 0) {
        p[3] = p[3] - 1u;
        usys_sigqueue(0, SIGRTMIN, 0xE2u);
    }

    usys_yield();               /* 投递点 */

    p[0] = p[0] - 1u;
}

/*
 * 阶段6: 自定义 sa_mask 的观察点。
 *   p[0] = SIGUSR2 收到的次数
 *   p[1] = SIGUSR2 到达时是否正处在 SIGUSR1 的 handler 里
 *   p[2] = 当前是否在 SIGUSR1 handler 里
 */
static void USER_TEXT sig_handler_mask(int sig, u32 val)
{
    volatile u32 *p = (volatile u32 *)(uintptr_t)USER_DATA_VADDR;

    (void)val;

    if (sig == SIGUSR1) {
        p[2] = 1;
        usys_yield();
        usys_yield();
        usys_yield();
        p[2] = 0;
    } else {
        p[0] = p[0] + 1u;
        p[1] = p[2];
    }
}

/*
 * 阶段8: SA_SIGINFO 的 handler。
 *   p[0] = 次数
 *   p[1] = 信号号
 *   p[2] = si_pid
 *   p[3] = si_code
 *   p[4] = si_value
 */
static void USER_TEXT sig_handler_info(int sig, mos_siginfo_t *info)
{
    volatile u32 *p = (volatile u32 *)(uintptr_t)USER_DATA_VADDR;

    p[0] = p[0] + 1u;
    p[1] = (u32)sig;
    if (info != 0) {
        p[2] = (u32)info->si_pid;
        p[3] = (u32)info->si_code;
        p[4] = info->si_value;
    } else {
        p[2] = 0xFFFFFFFFu;
    }
}

/*
 * 阶段12: 同步异常信号 handler。
 *
 * 父进程在 p[5]/p[6] 里预先写好"期望的 si_addr / si_code", 子进程
 * 触发故障后 handler 读 siginfo 比对, 一致就以 42 退出, 否则 41。
 * 用退出码回传结果, 是因为 handler 直接 usys_exit, 父进程 wait 就能
 * 判断 —— 不需要共享内存。
 */
static void USER_TEXT sig_handler_segv(int sig, mos_siginfo_t *info)
{
    volatile u32 *p = (volatile u32 *)(uintptr_t)USER_DATA_VADDR;
    u32 ok = 1;

    if (sig != SIGSEGV || info == 0) {
        ok = 0;
    } else {
        p[1] = (u32)info->si_code;
        p[2] = info->si_addr;
        if (info->si_addr != p[5] || (u32)info->si_code != p[6]) {
            ok = 0;
        }
    }
    usys_exit(ok ? 42 : 41);
}

/*
 * v0.7 阶段13: SA_SIGINFO 的第三个参数 —— ucontext。
 *
 * 这是一个"探测式访问"的写法: 读一个非法地址, 如果 fault 就把这条
 * load 的目标寄存器填成哨兵值, 再跳过它继续执行, 进程不会被终止。
 *
 * 故障指令是 32 位 ARM ldr/str 类, 目标/源寄存器在 bits[15:12]。
 * 只处理 r0-r12; 其它情况不修改 PC, 让内核重新投递 (最终按默认
 * 动作终止), 避免这里猜错指令长度把 PC 带到奇怪的地方。
 */
static void USER_TEXT sig_handler_fix(int sig, mos_siginfo_t *info,
                                      mos_ucontext_t *uc)
{
    u32 insn;
    u32 rd;

    if (sig != SIGSEGV || info == 0 || uc == 0 ||
        info->si_addr != 0x00100000u) {
        usys_exit(1);
    }

    insn = *(const volatile u32 *)(uintptr_t)uc->uc_mcontext.pc;
    rd   = (insn >> 12) & 0xFu;
    if (rd < 13) {
        uc->uc_mcontext.r[rd] = 0x5EC0DEADu;
    }
    uc->uc_mcontext.pc += 4;
}

/* 阶段8: SA_RESETHAND 测试用。handler 跑一次就给父进程的信号量加一 */
static void USER_TEXT sig_handler_reset(int sig, mos_siginfo_t *info)
{
    (void)sig;
    (void)info;
    usys_sem_post(4);
}

/**
 * 信号演示。
 *
 *   子进程 A: yield 若干次后给父进程发 SIGUSR1
 *   父进程  : 装好 handler 后轮转等信号; 收到后 handler 写私有数据页,
 *             sigreturn 回到等待循环, 父进程再 wait 回收子进程
 *   子进程 B: 把 SIGUSR2 恢复成默认动作后给自己发一个 —— 内核在
 *             kill 返回前按默认动作终止它, 父进程 wait 拿到 -12
 */
static void USER_TEXT u_signal(void)
{
    volatile u32 *seen = (volatile u32 *)(uintptr_t)USER_DATA_VADDR;
    s32 child;
    s32 code;
    s32 r;
    u32 i;
    u32 ok;

    *seen = 0;

    SAY(msg_sg1);
    if (usys_sigaction(SIGUSR1, sig_handler, sig_tramp) < 0) {
        SAY(msg_sg8);
        usys_exit(0);
    }

    /* ---- 子进程 A: 发 SIGUSR1 ---- */
    child = usys_fork();
    if (child == 0) {
        for (i = 0; i < 300; i++) {
            usys_yield();
        }
        usys_kill(usys_getppid(), SIGUSR1);
        usys_exit(0);
    }
    if (child < 0) {
        SAY(msg_sg7);
        usys_exit(0);
    }

    for (i = 0; i < 5000 && *seen == 0; i++) {
        usys_yield();
    }

    if (*seen == SIGUSR1) {
        SAY(msg_sg2);
        say_hex(msg_empty, *seen, msg_nl);
        SAY(msg_sg3);
    } else {
        SAY(msg_sg6);
    }

    code = -1;
    usys_wait(child, &code);
    SAY(msg_sg4);

    /* ---- 子进程 B: 默认动作终止 ---- */
    child = usys_fork();
    if (child == 0) {
        usys_sigaction(SIGUSR2, 0, 0);
        usys_kill(0, SIGUSR2);      /* 发给自己的信号在 kill 返回前生效 */
        usys_exit(7);               /* 不会执行到这里 */
    }
    if (child < 0) {
        SAY(msg_sg7);
        usys_exit(0);
    }

    code = 0;
    r = usys_wait(child, &code);
    if (r == child && code == -12) {
        SAY(msg_sg5);
    } else {
        SAY(msg_sg6);
    }

    /* ---- v0.7 阶段3: 屏蔽字 ---- */
    *seen = 0;
    SAY(msg_sk1);
    if (usys_sigprocmask(SIG_BLOCK, 1u << SIGUSR1, 0) < 0) {
        SAY(msg_sk7);
        usys_exit(0);
    }
    usys_kill(0, SIGUSR1);

    for (i = 0; i < 200; i++) {
        usys_yield();
    }

    if (*seen == 0) {
        SAY(msg_sk2);
    } else {
        SAY(msg_sk8);
    }

    SAY(msg_sk3);
    usys_sigprocmask(SIG_UNBLOCK, 1u << SIGUSR1, 0);

    /* 解除屏蔽的系统调用返回时, 内核在回用户态之前就把 handler 投递了 */
    if (*seen == SIGUSR1) {
        SAY(msg_sk4);
    } else {
        SAY(msg_sg6);
    }

    /* ---- v0.7 阶段3: 信号唤醒阻塞在信号量上的任务 ---- */
    SAY(msg_sk5);
    child = usys_fork();
    if (child == 0) {
        for (i = 0; i < 2000; i++) {
            usys_yield();
        }
        usys_kill(usys_getppid(), SIGUSR1);
        usys_exit(0);
    }
    if (child < 0) {
        SAY(msg_sg7);
        usys_exit(0);
    }

    *seen = 0;
    r = usys_sem_wait(0);       /* count=0, 阻塞; 被上面的子进程打断 */
    if (r == -EINTR && *seen == SIGUSR1) {
        SAY(msg_sk6);
    } else {
        SAY(msg_sk7);
    }

    code = 0;
    usys_wait(child, &code);

    /* ================= v0.7 阶段4: 排队 / SIG_IGN / 优先级 ================= */

    /*
     * 实时信号排队: 屏蔽 SIGRTMIN, 连发 3 次, 解除屏蔽后 handler
     * 应该跑 3 次。普通信号只会保留一份, 这个对比就是 POSIX 里
     * "标准信号会丢, 实时信号不会" 的那条规则。
     */
    SAY(msg_rt1);
    if (usys_sigaction(SIGRTMIN, sig_handler_rt, sig_tramp) < 0) {
        SAY(msg_sg7);
        usys_exit(0);
    }

    *seen = 0;
    usys_sigprocmask(SIG_SETMASK, 1u << SIGRTMIN, 0);
    usys_kill(0, SIGRTMIN);
    usys_kill(0, SIGRTMIN);
    usys_kill(0, SIGRTMIN);
    for (i = 0; i < 100; i++) {
        usys_yield();
    }
    if (*seen == 0) {
        SAY(msg_rt2);
    } else {
        SAY(msg_rt_bad);
    }

    usys_sigprocmask(SIG_SETMASK, 0, 0);
    for (i = 0; i < 100; i++) {
        usys_yield();
    }
    if (*seen == 3 && seen[1] == SIGRTMIN && seen[2] == SIGRTMIN &&
        seen[3] == SIGRTMIN) {
        SAY(msg_rt3);
    } else {
        SAY(msg_rt_bad);
    }

    /*
     * 优先级: 实时信号段 (24..31) 整体优先于普通信号。
     * 同时挂起 SIGUSR1 和 SIGRTMIN, RT 应该先投递, 即使 USR1
     * 的编号更小。
     */
    *seen = 0;
    /*
     * USR1 换成记录顺序的 handler, 否则它会覆盖掉计数。
     *
     * RTMIN 的 handler 里把 USR1 一起屏蔽掉 (v0.7 阶段6 的 sa_mask):
     * 不这么做的话, 如果 tick 恰好在 RT handler 刚进入、还没记录
     * 的时候到达, 嵌套的 USR1 会先写槽位, 记录的"顺序"就不代表
     * 内核的投递顺序了。屏蔽之后 RT handler 一定先完整跑完。
     */
    usys_sigaction(SIGUSR1, sig_handler_rt, sig_tramp);
    usys_sigaction_ex(SIGRTMIN, sig_handler_rt, sig_tramp,
                      0, 1u << SIGUSR1);
    usys_sigprocmask(SIG_SETMASK, (1u << SIGRTMIN) | (1u << SIGUSR1), 0);
    usys_kill(0, SIGUSR1);
    usys_kill(0, SIGRTMIN);
    usys_sigprocmask(SIG_SETMASK, 0, 0);
    for (i = 0; i < 100; i++) {
        usys_yield();
    }
    if (*seen == 2 && seen[1] == SIGRTMIN && seen[2] == SIGUSR1) {
        SAY(msg_prio_ok);
    } else {
        SAY(msg_prio_bad);
    }

    /*
     * SIG_IGN: 忽略 SIGUSR2 之后 kill 自己, 不能死。
     */
    SAY(msg_ign1);
    usys_sigaction(SIGUSR2, (void (*)(int))SIG_IGN, 0);
    usys_kill(0, SIGUSR2);
    for (i = 0; i < 50; i++) {
        usys_yield();
    }
    SAY(msg_ign2);

    /* ================= v0.7 阶段5: 信号值 (sigqueue) ================= */

    /*
     * 普通信号不排队: 屏蔽住 SIGUSR2, 连发两个值。解除屏蔽后
     * 只投递一次, 而且保留的是第一个值 (后到的 sigval 丢掉)。
     */
    SAY(msg_q1);
    usys_sigaction(SIGUSR2, (void (*)(int))sig_handler_val, sig_tramp);
    *seen = 0;
    usys_sigprocmask(SIG_SETMASK, 1u << SIGUSR2, 0);
    usys_sigqueue(0, SIGUSR2, 0x1111u);
    usys_sigqueue(0, SIGUSR2, 0x2222u);
    for (i = 0; i < 50; i++) {
        usys_yield();
    }
    if (*seen != 0) {
        SAY(msg_qbad);
    }

    usys_sigprocmask(SIG_SETMASK, 0, 0);
    for (i = 0; i < 100; i++) {
        usys_yield();
    }
    if (*seen == 1u && seen[1] == SIGUSR2 && seen[2] == 0x1111u) {
        SAY(msg_q2);
    } else {
        SAY(msg_qbad);
    }

    /*
     * 实时信号排队: 三个值应该按 FIFO 各投递一次。
     */
    SAY(msg_q3);
    usys_sigaction(SIGRTMAX, (void (*)(int))sig_handler_val, sig_tramp);
    *seen = 0;
    usys_sigprocmask(SIG_SETMASK, 1u << SIGRTMAX, 0);
    usys_sigqueue(0, SIGRTMAX, 0xC1u);
    usys_sigqueue(0, SIGRTMAX, 0xC2u);
    usys_sigqueue(0, SIGRTMAX, 0xC3u);
    usys_sigprocmask(SIG_SETMASK, 0, 0);
    for (i = 0; i < 100; i++) {
        usys_yield();
    }
    if (*seen == 3u &&
        seen[1] == SIGRTMAX && seen[2] == 0xC1u &&
        seen[3] == SIGRTMAX && seen[4] == 0xC2u &&
        seen[5] == SIGRTMAX && seen[6] == 0xC3u) {
        SAY(msg_q4);
    } else {
        SAY(msg_qbad);
    }

    /*
     * 跨任务: 子进程继承 handler, 父进程把 0x42 发过去,
     * 子进程的 handler 直接以这个值退出, 父进程 wait 拿到退出码。
     */
    SAY(msg_q5);
    usys_sigaction(SIGUSR1, (void (*)(int))sig_exit_val, sig_tramp);
    child = usys_fork();
    if (child == 0) {
        for (i = 0; i < 200; i++) {
            usys_yield();
        }
        usys_exit(0);               /* 没收到信号才会走到这里 */
    }
    if (child < 0) {
        SAY(msg_qbad);
    } else {
        for (i = 0; i < 2; i++) {
            usys_yield();
        }
        usys_sigqueue(child, SIGUSR1, 0x42u);

        code = -1;
        r = usys_wait(child, &code);
        if (r == child && code == 0x42) {
            SAY(msg_q6);
        } else {
            SAY(msg_qbad);
        }
    }

    /* ================= v0.7 阶段6: SA_NODEFER / sa_mask ================= */

    /*
     * 默认行为: 同一个实时信号排队 3 份, handler 里不会嵌套自己。
     * handler 每次记录当前深度和最大深度。
     */
    SAY(msg_sa1);
    usys_sigaction(SIGRTMIN, (void (*)(int))sig_handler_nest, sig_tramp);
    seen[0] = 0;
    seen[1] = 0;
    seen[3] = 0;                /* auto-block 测试不重排 */
    usys_sigprocmask(SIG_SETMASK, 1u << SIGRTMIN, 0);
    usys_sigqueue(0, SIGRTMIN, 0xE1u);
    usys_sigqueue(0, SIGRTMIN, 0xE2u);
    usys_sigqueue(0, SIGRTMIN, 0xE3u);
    usys_sigprocmask(SIG_SETMASK, 0, 0);
    for (i = 0; i < 200; i++) {
        usys_yield();
    }

    if (seen[0] == 0 && seen[1] == 1) {
        SAY(msg_sa2);
    } else {
        SAY(msg_sabad);
    }

    /* SA_NODEFER: 不自动屏蔽当前信号, 同一个信号可以嵌套 */
    SAY(msg_sa3);
    if (usys_sigaction_ex(SIGRTMIN, (void (*)(int))sig_handler_nest,
                          sig_tramp, SA_NODEFER, 0) < 0) {
        SAY(msg_sabad);
    }
    seen[0] = 0;
    seen[1] = 0;
    seen[3] = 2;                /* handler 里再排两份, 共三层 */
    usys_sigprocmask(SIG_SETMASK, 1u << SIGRTMIN, 0);
    usys_sigqueue(0, SIGRTMIN, 0xE1u);
    usys_sigprocmask(SIG_SETMASK, 0, 0);
    for (i = 0; i < 200; i++) {
        usys_yield();
    }

    if (seen[0] == 0 && seen[1] >= 3) {
        SAY(msg_sa4);
    } else {
        SAY(msg_sabad);
    }

    /*
     * sa_mask: SIGUSR1 的 handler 期间额外屏蔽 SIGUSR2。
     * 两个信号同时挂起时 USR1 先投递 (编号小), 它在 handler 里
     * 主动让出几次 CPU; 如果 sa_mask 生效, USR2 只能等 handler
     * 返回之后才进来。
     */
    SAY(msg_sa5);
    usys_sigaction_ex(SIGUSR1, (void (*)(int))sig_handler_mask, sig_tramp,
                      0, 1u << SIGUSR2);
    usys_sigaction(SIGUSR2, (void (*)(int))sig_handler_mask, sig_tramp);
    seen[0] = 0;
    seen[1] = 0xFFFFFFFFu;
    seen[2] = 0;
    usys_sigprocmask(SIG_SETMASK, (1u << SIGUSR1) | (1u << SIGUSR2), 0);
    usys_kill(0, SIGUSR1);
    usys_kill(0, SIGUSR2);
    usys_sigprocmask(SIG_SETMASK, 0, 0);
    for (i = 0; i < 200; i++) {
        usys_yield();
    }

    if (seen[0] == 1 && seen[1] == 0) {
        SAY(msg_sa6);
    } else {
        SAY(msg_sabad);
    }

    /* ================= v0.7 阶段8: siginfo / 队列满 / SA_RESETHAND ================= */

    /*
     * SA_SIGINFO: 子进程用 kill 发 SIGUSR1, handler 检查 si_pid 是不是
     * 子进程、si_code 是不是 SI_USER、value 是不是 0。
     */
    SAY(msg_in1);
    usys_sigaction_ex(SIGUSR1, (void (*)(int))sig_handler_info, sig_tramp,
                      SA_SIGINFO, 0);
    seen[0] = 0;
    seen[1] = 0;
    seen[2] = 0;
    seen[3] = 0xFFFFFFFFu;
    seen[4] = 0xFFFFFFFFu;

    child = usys_fork();
    if (child == 0) {
        for (i = 0; i < 300; i++) {
            usys_yield();
        }
        usys_kill(usys_getppid(), SIGUSR1);
        usys_exit(0);
    }
    if (child < 0) {
        SAY(msg_sg7);
        usys_exit(0);
    }

    for (i = 0; i < 5000 && seen[0] == 0; i++) {
        usys_yield();
    }
    if (seen[0] == 1u && seen[1] == SIGUSR1 && seen[2] == (u32)child &&
        seen[3] == SI_USER && seen[4] == 0u) {
        SAY(msg_in2);
    } else {
        SAY(msg_inbad);
    }
    code = -1;
    usys_wait(child, &code);

    /* sigqueue 自己: si_pid 是自己, si_code 是 SI_QUEUE, 值 0x77 */
    SAY(msg_in3);
    seen[0] = 0;
    seen[3] = 0xFFFFFFFFu;
    seen[4] = 0xFFFFFFFFu;
    usys_sigprocmask(SIG_SETMASK, 1u << SIGUSR1, 0);
    usys_sigqueue(0, SIGUSR1, 0x77u);
    usys_sigprocmask(SIG_SETMASK, 0, 0);
    for (i = 0; i < 200; i++) {
        usys_yield();
    }
    if (seen[0] == 1u && seen[2] == (u32)usys_getpid() &&
        seen[3] == SI_QUEUE && seen[4] == 0x77u) {
        SAY(msg_in4);
    } else {
        SAY(msg_inbad);
    }

    /* 未定义的 flags 位必须被拒绝, 不能静默忽略 */
    if (usys_sigaction_ex(SIGUSR2, (void (*)(int))sig_handler_info,
                          sig_tramp, 8u, 0) == -EINVAL) {
        SAY(msg_in5);
    } else {
        SAY(msg_inbad);
    }

    /*
     * 实时队列满: 8 个槽位全部占满之后, 第 9 次 sigqueue 返回 -EAGAIN。
     * 解除屏蔽后 8 份都要投递, 说明前 8 次没有丢。
     */
    SAY(msg_qf1);
    usys_sigaction(SIGRTMAX, (void (*)(int))sig_handler_val, sig_tramp);
    seen[0] = 0;
    usys_sigprocmask(SIG_SETMASK, 1u << SIGRTMAX, 0);
    ok = 1;
    for (i = 0; i < MOS_SIG_MAXPENDING; i++) {
        if (usys_sigqueue(0, SIGRTMAX, i + 1u) < 0) {
            ok = 0;
        }
    }
    r = usys_sigqueue(0, SIGRTMAX, 9u);
    usys_sigprocmask(SIG_SETMASK, 0, 0);
    for (i = 0; i < 300; i++) {
        usys_yield();
    }
    if (ok && r == -EAGAIN && seen[0] == (u32)MOS_SIG_MAXPENDING) {
        SAY(msg_qf2);
    } else {
        SAY(msg_qfbad);
    }

    /*
     * SA_RESETHAND: 子进程装 SA_RESETHAND 后排队两份 SIGRTMIN。
     * 第一份进 handler, 处置方式随即复位; handler 返回、屏蔽字恢复后
     * 第二份按默认动作把子进程杀掉, 父进程 wait 拿到 -SIGRTMIN。
     * 信号量 4 的计数用来证明 handler 确实跑过一次。
     */
    SAY(msg_rs1);
    child = usys_fork();
    if (child == 0) {
        usys_sigaction_ex(SIGRTMIN, (void (*)(int))sig_handler_reset, sig_tramp,
                          SA_RESETHAND | SA_SIGINFO, 0);
        usys_sigprocmask(SIG_SETMASK, 1u << SIGRTMIN, 0);
        usys_sigqueue(0, SIGRTMIN, 1u);
        usys_sigqueue(0, SIGRTMIN, 2u);
        usys_sigprocmask(SIG_SETMASK, 0, 0);
        usys_exit(7);               /* 第二份没杀掉的话会走到这里 */
    }
    if (child < 0) {
        SAY(msg_rsbad);
    } else {
        code = 0;
        r = usys_wait(child, &code);
        if (r == child && code == -SIGRTMIN && usys_sem_wait(4) == 0) {
            SAY(msg_rs2);
        } else {
            SAY(msg_rsbad);
        }
    }

    /* 恢复默认动作, 免得影响后面的 demo */
    usys_sigaction(SIGUSR1, 0, 0);
    usys_sigaction(SIGUSR2, 0, 0);
    usys_sigaction(SIGRTMIN, 0, 0);
    usys_sigaction(SIGRTMAX, 0, 0);
    usys_sigprocmask(SIG_SETMASK, 0, 0);

    usys_exit(0);
}

/* =========================== SIGCHLD / sigsuspend 演示 (v0.7 阶段9) =========================== */

static const char msg_cd1[] USER_RODATA =
    "[user] u_chld  : install SIGCHLD handler, fork a child that exits 7\n";
static const char msg_cd2[] USER_RODATA =
    "[user] u_chld  : wait reaped the child, SIGCHLD carried pid/code/value — OK\n";
static const char msg_cd3[] USER_RODATA =
    "[user] u_chld  : SIGCHLD did not interrupt wait — FAILED\n";
static const char msg_cd4[] USER_RODATA =
    "[user] u_chld  : block SIGCHLD, fork a child, then sigsuspend for it\n";
static const char msg_cd5[] USER_RODATA =
    "[user] u_chld  : sigsuspend returned -EINTR and the old mask came back — OK\n";
static const char msg_cd6[] USER_RODATA =
    "[user] u_chld  : sigsuspend test FAILED\n";
static const char msg_cd7[] USER_RODATA =
    "[user] u_chld  : restore default action, let a child exit, keep sleeping\n";
static const char msg_cd8[] USER_RODATA =
    "[user] u_chld  : still alive — SIGCHLD default action is ignore — OK\n";
static const char msg_cd10[] USER_RODATA =
    "[user] u_chld  : block SIGUSR1, kill self, read sigpending\n";
static const char msg_cd11[] USER_RODATA =
    "[user] u_chld  : sigpending reported the blocked signal — OK\n";
static const char msg_cd12[] USER_RODATA =
    "[user] u_chld  : sigpending test FAILED\n";
static const char msg_cd13[] USER_RODATA =
    "[user] u_chld  : fork FAILED\n";

static void USER_TEXT sig_handler_chld(int sig, mos_siginfo_t *info)
{
    volatile u32 *p = (volatile u32 *)(uintptr_t)USER_DATA_VADDR;

    p[0] = p[0] + 1u;
    p[1] = (u32)sig;
    if (info != 0) {
        p[2] = (u32)info->si_pid;
        p[3] = (u32)info->si_code;
        p[4] = info->si_value;
    } else {
        p[2] = 0xFFFFFFFFu;
    }
}

static void USER_TEXT sig_handler_count(int sig, u32 val)
{
    volatile u32 *p = (volatile u32 *)(uintptr_t)USER_DATA_VADDR;

    (void)sig;
    (void)val;
    p[7] = p[7] + 1u;
}

/**
 * SIGCHLD / sigsuspend / sigpending 演示 (v0.7 阶段9)。
 *
 * 数据页布局:
 *   p[0]  SIGCHLD handler 次数
 *   p[1]  si_signo
 *   p[2]  si_pid
 *   p[3]  si_code
 *   p[4]  si_value (子进程退出码)
 *   p[6]  sigpending 读回的位图
 *   p[7]  SIGUSR1 handler 次数
 */
static void USER_TEXT u_chld(void)
{
    volatile u32 *p = (volatile u32 *)(uintptr_t)USER_DATA_VADDR;
    s32 child;
    s32 code;
    s32 r;
    u32 i;
    u32 pend = 0;

    for (i = 0; i < 8; i++) {
        p[i] = 0;
    }

    /* ---------- 1. 子进程退出 → SIGCHLD, wait 照常拿到退出码 ---------- */
    SAY(msg_cd1);
    if (usys_sigaction_ex(SIGCHLD, (void (*)(int))sig_handler_chld, sig_tramp,
                          SA_SIGINFO, 0) < 0) {
        SAY(msg_cd6);
        usys_exit(0);
    }

    child = usys_fork();
    if (child == 0) {
        usys_exit(7);
    }
    if (child < 0) {
        SAY(msg_cd13);
        usys_exit(0);
    }

    code = -1;
    r = usys_wait(child, &code);

    /*
     * wait 在阻塞期间被子进程退出唤醒。如果内核把这次唤醒当成
     * "被信号打断", r 会是 -EINTR 而不是子进程 pid —— 这是阶段9
     * 要修的语义。返回用户态时 SIGCHLD handler 已经跑过。
     */
    if (r == child && code == 7 &&
        p[0] == 1u && p[1] == SIGCHLD &&
        p[2] == (u32)child && p[3] == SI_CHLD && p[4] == 7u) {
        SAY(msg_cd2);
    } else {
        SAY(msg_cd3);
        say_hex(msg_empty, (u32)r, msg_nl);
        say_hex(msg_empty, (u32)code, msg_nl);
    }

    /* ---------- 2. sigsuspend 等子进程 ---------- */
    SAY(msg_cd4);
    p[0] = 0;
    p[4] = 0;

    /*
     * 先把 SIGCHLD 屏蔽住, 再用 sigsuspend 临时换成"只放行 SIGCHLD"
     * 的屏蔽字挂起 —— 这是 sigsuspend 的标准用法: 检查 pending 和
     * 挂起之间没有窗口。子进程退出把父进程唤醒之后, 内核恢复原来的
     * 屏蔽字 (SIGCHLD 仍被屏蔽), 所以下面还要手动解除一次。
     */
    usys_sigprocmask(SIG_BLOCK, 1u << SIGCHLD, 0);

    child = usys_fork();
    if (child == 0) {
        usys_exit(5);
    }
    if (child < 0) {
        SAY(msg_cd13);
        usys_exit(0);
    }

    r = usys_sigsuspend(0xFFFFFFFFu & ~(1u << SIGCHLD));

    usys_sigprocmask(SIG_UNBLOCK, 1u << SIGCHLD, 0);
    for (i = 0; i < 100; i++) {
        usys_yield();
    }

    code = -1;
    if (usys_wait(child, &code) == child && code == 5 &&
        r == -EINTR && p[0] == 1u && p[4] == 5u) {
        SAY(msg_cd5);
    } else {
        SAY(msg_cd6);
        say_hex(msg_empty, (u32)r, msg_nl);
        say_hex(msg_empty, (u32)code, msg_nl);
        say_hex(msg_empty, p[0], msg_nl);
    }

    /* ---------- 3. 默认动作: 忽略 ---------- */
    SAY(msg_cd7);
    usys_sigaction(SIGCHLD, 0, 0);

    child = usys_fork();
    if (child == 0) {
        usys_exit(0);
    }
    if (child < 0) {
        SAY(msg_cd13);
        usys_exit(0);
    }

    usys_wait(child, &code);
    usys_sleep(20);             /* 给 SIGCHLD 投递留出一次 tick */

    /*
     * 走到这里说明 SIGCHLD 的默认动作没有终止进程。
     * 如果内核把它当成"没装 handler 就杀", 本任务根本回不来。
     */
    SAY(msg_cd8);

    /* ---------- 4. sigpending 查询 ---------- */
    SAY(msg_cd10);
    usys_sigaction_ex(SIGUSR1, (void (*)(int))sig_handler_count, sig_tramp,
                      SA_SIGINFO, 0);
    usys_sigprocmask(SIG_BLOCK, 1u << SIGUSR1, 0);
    usys_kill(0, SIGUSR1);
    p[6] = 0;
    if (usys_sigpending(&pend) == 0 && (pend & (1u << SIGUSR1)) != 0) {
        SAY(msg_cd11);
    } else {
        SAY(msg_cd12);
        say_hex(msg_empty, pend, msg_nl);
    }

    usys_sigprocmask(SIG_SETMASK, 0, 0);
    for (i = 0; i < 100; i++) {
        usys_yield();
    }
    if (p[7] != 1u) {
        SAY(msg_cd12);
    }

    usys_sigaction(SIGUSR1, 0, 0);
    usys_exit(0);
}

/* =========================== SIGSTOP / SIGCONT 演示 (v0.7 阶段10) =========================== */

static const char msg_sp1[] USER_RODATA =
    "[user] u_stop  : SIGSTOP/SIGKILL cannot be caught — sigaction rejected\n";
static const char msg_sp2[] USER_RODATA =
    "[user] u_stop  : fork a child that posts sem 5 once per round\n";
static const char msg_sp3[] USER_RODATA =
    "[user] u_stop  : child stopped, counter frozen — SIGSTOP OK\n";
static const char msg_sp4[] USER_RODATA =
    "[user] u_stop  : counter still moving after SIGSTOP — FAILED\n";
static const char msg_sp5[] USER_RODATA =
    "[user] u_stop  : child resumed and the counter grows again — SIGCONT OK\n";
static const char msg_sp6[] USER_RODATA =
    "[user] u_stop  : child did not resume — SIGCONT FAILED\n";
static const char msg_sp7[] USER_RODATA =
    "[user] u_stop  : SIGKILL reaped with -9 — OK\n";
static const char msg_sp8[] USER_RODATA =
    "[user] u_stop  : SIGKILL test FAILED\n";
static const char msg_sp9[] USER_RODATA =
    "[user] u_stop  : fork FAILED\n";
static const char msg_sp10[] USER_RODATA =
    "[user] u_stop  : SIGSTOP was catchable — FAILED\n";

/** 子进程: 每轮给信号量 5 加一, 再让出 CPU —— 计数器就是它的"心跳" */
static void USER_TEXT u_stop_child(void)
{
    u32 i;

    for (i = 0; i < 5000; i++) {
        usys_sem_post(5);
        usys_yield();
    }
    usys_exit(0);
}

/**
 * SIGSTOP / SIGCONT / SIGKILL 演示。
 *
 * 父进程 fork 一个不停给信号量加一的子进程:
 *   1. 给它发 SIGSTOP, 睡一会, 看计数是否冻结
 *   2. 发 SIGCONT, 看计数是否继续增长
 *   3. 发 SIGKILL, wait 回收, 退出码应该是 -9
 *
 * 父子同优先级, yield 轮转, 所以父进程读计数和子进程加计数会
 * 交错进行。
 */
static void USER_TEXT u_stop(void)
{
    volatile u32 *seen = (volatile u32 *)(uintptr_t)USER_DATA_VADDR;
    s32 child;
    s32 code;
    s32 r;
    s32 v1;
    s32 v2;
    u32 i;

    for (i = 0; i < 8; i++) {
        seen[i] = 0;
    }

    /* ---------- 1. SIGSTOP / SIGKILL 不可捕获 ---------- */
    if (usys_sigaction(SIGSTOP, (void (*)(int))sig_handler_count,
                       sig_tramp) == -EINVAL &&
        usys_sigaction(SIGKILL, (void (*)(int))sig_handler_count,
                       sig_tramp) == -EINVAL) {
        SAY(msg_sp1);
    } else {
        SAY(msg_sp10);
    }

    /*
     * SIGCHLD 用 handler 记下退出码。SIGKILL 的退出码既可以通过
     * wait 的 code 输出拿, 也会随 SIGCHLD 的 si_value 一起送到,
     * 这里以后者为准 —— 两个通道都通才是真的通。
     */
    usys_sigaction_ex(SIGCHLD, (void (*)(int))sig_handler_chld, sig_tramp,
                      SA_SIGINFO, 0);

    /* ---------- 2. fork 一个持续"心跳"的子进程 ---------- */
    SAY(msg_sp2);
    child = usys_fork();
    if (child == 0) {
        u_stop_child();
        usys_exit(0);
    }
    if (child < 0) {
        SAY(msg_sp9);
        usys_exit(0);
    }

    /* 等心跳跑起来 */
    for (i = 0; i < 5000 && usys_sem_value(5) < 20; i++) {
        usys_yield();
    }

    /* ---------- 3. SIGSTOP: 计数应该冻结 ---------- */
    usys_kill(child, SIGSTOP);

    /*
     * 让出很多轮来"等一段时间"。这里不用 sleep: 父子同优先级,
     * yield 会轮转, 子进程如果没停住就有充分机会继续加计数。
     */
    for (i = 0; i < 300; i++) {
        usys_yield();
    }
    v1 = usys_sem_value(5);

    for (i = 0; i < 2000; i++) {
        usys_yield();
    }
    v2 = usys_sem_value(5);

    if (v2 == v1) {
        SAY(msg_sp3);
    } else {
        SAY(msg_sp4);
        say_hex(msg_empty, (u32)v1, msg_nl);
        say_hex(msg_empty, (u32)v2, msg_nl);
    }

    /* ---------- 4. SIGCONT: 计数继续增长 ---------- */
    usys_kill(child, SIGCONT);
    for (i = 0; i < 5000 && usys_sem_value(5) < v2 + 20; i++) {
        usys_yield();
    }
    if (usys_sem_value(5) >= v2 + 20) {
        SAY(msg_sp5);
    } else {
        SAY(msg_sp6);
    }

    /* ---------- 5. SIGKILL: 立即终止, 父进程 wait 到 -9 ---------- */
    usys_kill(child, SIGKILL);
    code = 0;
    r = usys_wait(child, &code);
    if (r == child && code == -SIGKILL &&
        seen[2] == (u32)child && (s32)seen[4] == -SIGKILL) {
        SAY(msg_sp7);
    } else {
        SAY(msg_sp8);
        say_hex(msg_empty, (u32)r, msg_nl);
        say_hex(msg_empty, (u32)code, msg_nl);
        say_hex(msg_empty, seen[4], msg_nl);
    }

    usys_exit(0);
}

/* =========================== 内核侧初始化 =========================== */

extern u8 _user_text_start;
extern u8 _user_text_end;
extern u8 _l1_pool_start;
extern u8 _l1_pool_end;

/** 创建用户任务并打印它的地址空间 */
static task_t *create_user(const char *name, void (*entry)(void), u32 prio)
{
    task_t *t = task_create_user(entry, name, prio, STACK_4K, STACK_4K);

    if (!t) {
        printf("[FAIL] create %s\n", name);
        return NULL;
    }

    printf("[AS] %s slot=%u asid=%u prio=%u L1=%X L2=%X (data/stack on demand)\n",
           name, t->as_slot, t->asid, t->priority, t->l1_phys, t->l2_phys);
    return t;
}

/* =========================== 地址空间回收演示 (v0.6 阶段5) =========================== */

#define POOL_WAVE_TASKS 8

static const char msg_spawn[] USER_RODATA =
    "[user] u_spawn : running in a recycled address space\n";

/* =========================== alarm 演示 (v0.7 阶段11) =========================== */

static const char msg_al1[] USER_RODATA =
    "[user] u_alarm : install SIGALRM handler, alarm(1), wait in sigsuspend\n";
static const char msg_al2[] USER_RODATA =
    "[user] u_alarm : woke after     = ";
static const char msg_al3[] USER_RODATA =
    "[user] u_alarm : si_code        = ";
static const char msg_al4[] USER_RODATA =
    "[user] u_alarm : one-shot alarm delivered SIGALRM with SI_ALRM — OK\n";
static const char msg_al5[] USER_RODATA =
    "[user] u_alarm : cancel returned remaining seconds = ";
static const char msg_al6[] USER_RODATA =
    "[user] u_alarm : cancel worked, no extra signal after 300ms — OK\n";
static const char msg_al7[] USER_RODATA =
    "[user] u_alarm : setitimer 200/100ms, three SIGALRM via sigsuspend\n";
static const char msg_al8[] USER_RODATA =
    "[user] u_alarm : interval handler hits = ";
static const char msg_al9[] USER_RODATA =
    "[user] u_alarm : interval timer OK\n";
static const char msg_al10[] USER_RODATA =
    "[user] u_alarm : alarm test FAILED\n";

/*
 * SIGALRM handler (SA_SIGINFO):
 *   p[0] = 次数
 *   p[1] = 信号号
 *   p[2] = si_code (SI_ALRM)
 *   p[3] = si_pid  (定时器发的是 0)
 */
static void USER_TEXT sig_handler_alrm(int sig, mos_siginfo_t *info)
{
    volatile u32 *p = (volatile u32 *)(uintptr_t)USER_DATA_VADDR;
    u32 i = p[0];

    p[0] = i + 1u;
    if (i == 0) {
        p[1] = (u32)sig;
        p[2] = info ? (u32)info->si_code : 0xFFFFFFFFu;
        p[3] = info ? (u32)info->si_pid  : 0xFFFFFFFFu;
    }
}

/**
 * alarm / setitimer 演示。
 *
 *   1. alarm(1) 后 sigsuspend: 内核在 tick 里到期时投递 SIGALRM,
 *      把挂起的任务唤醒; sigsuspend 返回 -EINTR, handler 在返回
 *      用户态之后执行。检查 si_code = SI_ALRM、等待时长 >= 1000ms。
 *   2. alarm(2) 后立刻 alarm(0) 取消: 返回剩余秒数, 之后 300ms
 *      内不应该再收到信号。
 *   3. setitimer(200, 100) 重复三次: 每次 sigsuspend 等一个
 *      SIGALRM, 验证重复定时器按间隔连续投递。
 */
static void USER_TEXT u_alarm(void)
{
    volatile u32 *p = (volatile u32 *)(uintptr_t)USER_DATA_VADDR;
    u32 t0, elapsed;
    s32 r, left;
    u32 i;

    p[0] = 0; p[1] = 0; p[2] = 0; p[3] = 0;

    if (usys_sigaction_ex(SIGALRM, (void (*)(int))sig_handler_alrm,
                          sig_tramp, SA_SIGINFO, 0) < 0) {
        SAY(msg_al10);
        usys_exit(0);
    }

    /* ---- 1. 一次性 alarm 打断 sigsuspend ---- */
    SAY(msg_al1);
    t0 = usys_uptime();
    (void)usys_alarm(1);
    r = usys_sigsuspend(0);
    elapsed = usys_uptime() - t0;

    SAY(msg_al2);
    say_hex(msg_empty, elapsed, msg_nl);
    SAY(msg_al3);
    say_hex(msg_empty, p[2], msg_nl);

    if (r == -EINTR && p[0] == 1u && p[1] == SIGALRM &&
        p[2] == SI_ALRM && elapsed >= 1000u) {
        SAY(msg_al4);
    } else {
        SAY(msg_al10);
    }

    /* ---- 2. 取消: 返回剩余秒数, 之后不再发信号 ---- */
    (void)usys_alarm(2);
    left = usys_alarm(0);

    SAY(msg_al5);
    say_hex(msg_empty, (u32)left, msg_nl);

    usys_sleep(300);
    if (left >= 1 && p[0] == 1u) {
        SAY(msg_al6);
    } else {
        SAY(msg_al10);
    }

    /* ---- 3. 间隔定时器: 200ms 后第一次, 之后每 100ms 一次 ---- */
    p[0] = 0;
    SAY(msg_al7);
    usys_setitimer(200, 100);

    for (i = 0; i < 3u; i++) {
        usys_sigsuspend(0);
    }

    usys_setitimer(0, 0);

    SAY(msg_al8);
    say_hex(msg_empty, p[0], msg_nl);
    if (p[0] >= 3u) {
        SAY(msg_al9);
    } else {
        SAY(msg_al10);
    }

    usys_exit(0);
}

/** 一个用完就退出的短命用户任务, 用来反复占用/释放地址空间槽位 */
static void USER_TEXT u_spawn(void)
{
    usys_write(msg_spawn, (u32)(sizeof(msg_spawn) - 1));
    usys_exit(0);
}

/**
 * 回收演示的驱动任务 (内核态, 最低优先级)。
 *
 * 前面的 6 个用户任务都是优先级 1, 这个任务是 30, 所以它一开始
 * 根本轮不到 —— 等那 6 个都退出了才开始跑, 这时候 8 个槽位理论上
 * 全都空着。
 *
 * 每一轮创建 8 个 u_spawn (正好占满所有槽位), 然后 yield 让它们跑完。
 * 只有槽位真的被归还了, 第二轮才能再创建 8 个 —— 阶段4 的顺序切分
 * 分配器到第一轮结束就用光 8 个槽位, 第二轮必然失败。
 */
static void pool_manager(void)
{
    u32 wave;
    u32 i;
    u32 made;
    u32 free_before;

    /*
     * 先让一次。最后一个退出的 demo 任务在退出那一刻还是
     * current_task, 延迟回收队列会跳过它; 这次 yield 进 schedule()
     * 时已经换成本任务, 它占的槽位才真正还回来。
     */
    task_yield();

    printf("\n[POOL] address-space recycling demo\n");
    printf("[POOL] free slots: %u / %u, free frames: %u / %u\n",
           user_space_free_count(), USER_SPACE_SLOTS,
           frame_free_count(), frame_total());

    for (wave = 0; wave < 3; wave++) {
        free_before = user_space_free_count();
        if (free_before < POOL_WAVE_TASKS) {
            printf("[POOL] wave %u: only %u slots free, stop\n",
                   wave, free_before);
            break;
        }

        /*
         * 优先级用 30, 和本任务相同。task_create 只在"新任务优先级更高"
         * 时立刻调度, 同优先级不会插队, 8 个任务才能同时挂着。
         */
        made = 0;
        for (i = 0; i < POOL_WAVE_TASKS; i++) {
            if (!task_create_user(u_spawn, "u_spawn", 30, STACK_4K, STACK_4K)) {
                break;
            }
            made++;
        }
        printf("[POOL] wave %u: created %u tasks, free slots now %u, free frames %u\n",
               wave, made, user_space_free_count(), frame_free_count());

        /*
         * 让出 CPU。本任务被移到同优先级队尾, 前面 8 个 u_spawn
         * 依次跑完并退出, 全部死掉之后调度器才会重新选中本任务。
         */
        task_yield();

        /*
         * 再让一次。最后一个 u_spawn 退出时, 它是 current_task,
         * 回收队列会跳过它; 这次 yield 进入 schedule() 时已经
         * 不是它了, 资源才真正还回来。
         */
        task_yield();

        printf("[POOL] wave %u: spawn tasks gone, free slots = %u, free frames = %u\n",
               wave, user_space_free_count(), frame_free_count());
    }

    {
        u32 hits, misses, live, evict, bypass;
        u32 reclaimed = 0;

        page_cache_stats(&hits, &misses, &live, &evict, &bypass);
        printf("[POOL] page cache: %u hits, %u misses, %u live, "
               "%u evictions, %u bypass\n",
               hits, misses, live, evict, bypass);
        printf("[POOL] frames free before cache reclaim: %u / %u\n",
               frame_free_count(), frame_total());

        /* 驻留的缓存页是干净的, 可以随时丢掉 —— 证明它们不是泄漏 */
        while (page_cache_reclaim() == 0) {
            reclaimed++;
        }
        printf("[POOL] page cache reclaimed %u idle pages at shutdown\n",
               reclaimed);
    }

    /*
     * u_alarm 在定时器上阻塞, 会比 pool_mgr 晚结束。等它退出、把
     * 数据页和栈页还回来之后再做最终统计, 否则这里看到的是
     * "17/18 槽位、62/64 页框", 看起来像泄漏。
     */
    for (i = 0; i < 40u; i++) {
        if (user_space_free_count() == USER_SPACE_SLOTS &&
            frame_free_count() == frame_total()) {
            break;
        }
        task_sleep(100);
    }

    printf("[POOL] done — %u of %u slots free, %u of %u frames free\n",
           user_space_free_count(), USER_SPACE_SLOTS,
           frame_free_count(), frame_total());

    /*
     * 任务入口函数不能 return。
     * context_switch 里 lr 被填成入口地址, return 等于又跳回函数开头,
     * 再返回一次就飞到栈上的随机值去了。
     */
    while (1) {
        __asm__ volatile("WFI");
    }
}

void user_demo_init(void)
{
    printf("========================================\n");
    printf("  User Mode Demo (v0.7: fork/COW + exec + wait + lazy ELF + page cache\n");
    printf("                  + signals/siginfo + sigprocmask/EINTR + alarm)\n");
    printf("  user code : %X - %X (shared, read-only)\n",
           (u32)(uintptr_t)&_user_text_start,
           (u32)(uintptr_t)&_user_text_end);
    printf("  user data : %X (1 page, allocated on first touch)\n", USER_DATA_VADDR);
    printf("  guard     : %X (never mapped)\n", USER_GUARD_VADDR);
    printf("  user stack: %X - %X (up to %u KB, grows on demand)\n",
           USER_STACK_VADDR, USER_STACK_TOP, USER_STACK_MAX / 1024u);
    printf("  swap area : %u pages (%u KB), evict on frame exhaustion\n",
           swap_total(), swap_total() * 4u);
    printf("  L1 pool   : %X - %X (16KB each)\n",
           (u32)(uintptr_t)&_l1_pool_start,
           (u32)(uintptr_t)&_l1_pool_end);
    printf("========================================\n\n");

    /*
     * 创建顺序决定初始轮转顺序:
     * waiter 先跑并阻塞 → worker 唤醒它 → fault 打死自己 →
     * badptr 验证指针检查 → iso_a / iso_b 验证地址空间隔离
     */
    if (!create_user("u_waiter",  u_waiter,  1)) return;
    if (!create_user("u_worker",  u_worker,  1)) return;
    if (!create_user("u_fault",   u_fault,   1)) return;
    if (!create_user("u_badptr",  u_badptr,  1)) return;
    if (!create_user("u_iso_a",   u_iso_a,   1)) return;
    if (!create_user("u_iso_b",   u_iso_b,   1)) return;
    if (!create_user("u_fork",    u_fork,    1)) return;
    if (!create_user("u_exec",    u_exec,    1)) return;
    if (!create_user("u_elf",     u_elf,     1)) return;
    /*
     * u_wait 用优先级 2: 等前面 11 个 demo 都退出、槽位空出来之后
     * 再跑。fork 需要一个新的地址空间槽位, 12 个任务同时活着的时候
     * 槽位已经占满, 会直接拿到 -ENOMEM。
     */
    if (!create_user("u_wait",    u_wait,    2)) return;
    if (!create_user("u_signal",  u_signal,  2)) return;
    /*
     * u_chld 用优先级 3: 它要 fork 子进程, 等前面两批 (优先级 1/2)
     * 的 demo 退出、地址空间槽位空出来之后再跑。
     */
    if (!create_user("u_chld",    u_chld,    3)) return;
    /*
     * u_stop 也要 fork, 排在 u_chld 后面 (优先级 4), 等它退出后再跑。
     */
    if (!create_user("u_stop",    u_stop,    4)) return;
    if (!create_user("u_alarm",   u_alarm,   1)) return;
    if (!create_user("u_demand",  u_demand,  1)) return;
    if (!create_user("u_overflow", u_overflow, 1)) return;
    if (!create_user("u_swap",    u_swap,    1)) return;
    /*
     * u_segv 要顺序 fork 四个子进程。放在优先级 6: 等前面会 fork 的
     * 任务 (u_fork/u_wait/u_signal/u_chld/u_stop) 跑完腾出槽位,
     * 每次 fork 一个、wait 回收一个, 不需要额外的地址空间。
     */
    if (!create_user("u_segv",    u_segv,    6)) return;
    /*
     * u_pgrp 同时 fork 两个子进程, 放在优先级 7: 等前面所有会 fork
     * 的 demo 退出之后, 地址空间槽位足够同时容纳三个进程。
     */
    if (!create_user("u_pgrp",    u_pgrp,    7)) return;
    /*
     * u_session 会同时 fork 三个子进程 (会话测试的 d/e 顺序执行,
     * 之后 A/C 同时活着, 最后 B), 放在优先级 8: 等前面所有 demo
     * 退出、地址空间槽位全部空出来再跑。
     */
    if (!create_user("u_session", u_session, 8)) return;

    printf("\n[DEMO] 20 user tasks created, each with its own L1 page table\n");

    /*
     * 回收演示的驱动任务: 内核态, 优先级 30 (只比 IDLE 高)。
     * 前面 6 个用户任务是优先级 1, 所以它要等它们全部退出才开始跑。
     */
    task_create(pool_manager, "pool_mgr", 30, STACK_4K);
}
