#ifndef _NUVIX_SYSCALL_H
#define _NUVIX_SYSCALL_H

#include <nuvix/macro.h>
#include <asm/syscall.h>

#define SYSCALL_LIST(X)                                                        \
    X(openat)                                                                  \
    X(close)                                                                   \
    X(read)                                                                    \
    X(write)                                                                   \
    X(pipe2)                                                                   \
    X(readv)                                                                   \
    X(writev)                                                                  \
    X(setpgid)                                                                 \
    X(getpgid)                                                                 \
    X(getsid)                                                                  \
    X(setsid)                                                                  \
    X(umask)                                                                   \
    X(getpid)                                                                  \
    X(getuid)                                                                  \
    X(geteuid)                                                                 \
    X(getgid)                                                                  \
    X(getegid)                                                                 \
    X(gettid)                                                                  \
    X(dup)                                                                     \
    X(dup3)                                                                    \
    X(fcntl)                                                                   \
    X(fchmod)                                                                  \
    X(fchmodat)                                                                \
    X(fchownat)                                                                \
    X(fchown)                                                                  \
    X(faccessat)                                                               \
    X(exit)                                                                    \
    X(exit_group)                                                              \
    X(brk)                                                                     \
    X(mmap)                                                                    \
    X(munmap)                                                                  \
    X(mprotect)                                                                \
    X(kill)                                                                    \
    X(tkill)                                                                   \
    X(tgkill)                                                                  \
    X(rt_sigsuspend)                                                           \
    X(rt_sigaction)                                                            \
    X(rt_sigprocmask)                                                          \
    X(rt_sigpending)                                                           \
    X(rt_sigtimedwait)                                                         \
    X(rt_sigreturn)                                                            \
    X(clone)                                                                   \
    X(wait4)                                                                   \
    X(prlimit64)                                                               \
    X(getrusage)                                                               \
    X(execve)                                                                  \
    X(nanosleep)                                                               \
    X(getitimer)                                                               \
    X(setitimer)                                                               \
    X(clock_settime)                                                           \
    X(clock_gettime)                                                           \
    X(clock_nanosleep)                                                         \
    X(sched_getaffinity)                                                       \
    X(sched_yield)                                                             \
    X(uname)                                                                   \
    X(sysinfo)                                                                 \
    X(getresuid)                                                               \
    X(getresgid)                                                               \
    X(setuid)                                                                  \
    X(setgid)                                                                  \
    X(setreuid)                                                                \
    X(setregid)                                                                \
    X(setresuid)                                                               \
    X(setresgid)                                                               \
    X(getgroups)                                                               \
    X(setgroups)                                                               \
    X(getppid)                                                                 \
    X(chdir)                                                                   \
    X(getcwd)                                                                  \
    X(newfstatat)                                                              \
    X(fstat)                                                                   \
    X(statfs)                                                                  \
    X(fstatfs)                                                                 \
    X(getdents64)                                                              \
    X(ioctl)                                                                   \
    X(lseek)                                                                   \
    X(set_tid_address)                                                         \
    X(mknodat)                                                                 \
    X(mkdirat)                                                                 \
    X(unlinkat)                                                                \
    X(symlinkat)                                                               \
    X(linkat)                                                                  \
    X(renameat2)                                                               \
    X(utimensat)                                                               \
    X(ftruncate)                                                               \
    X(fchdir)                                                                  \
    X(pread64)                                                                 \
    X(pwrite64)                                                                \
    X(pselect6)                                                                \
    X(ppoll)                                                                   \
    X(readlinkat)                                                              \
    X(sync)                                                                    \
    X(fsync)                                                                   \
    X(umount2)                                                                 \
    X(mount)                                                                   \
    X(waitid)                                                                  \
    X(sigaltstack)                                                             \
    X(reboot)                                                                  \
    X(mremap)                                                                  \
    X(flock)                                                                   \
    IFDEF(CONFIG_TRACE_SYSRING, X(syslog))                                     \
    IFDEF(CONFIG_FUTEX, X(futex))                                              \
    IFDEF(CONFIG_FUTEX, X(set_robust_list))                                    \
    IFDEF(CONFIG_FUTEX, X(get_robust_list))                                    \
    IFDEF(CONFIG_NET, X(socket))                                               \
    IFDEF(CONFIG_NET, X(socketpair))                                           \
    IFDEF(CONFIG_NET, X(bind))                                                 \
    IFDEF(CONFIG_NET, X(listen))                                               \
    IFDEF(CONFIG_NET, X(accept))                                               \
    IFDEF(CONFIG_NET, X(connect))                                              \
    IFDEF(CONFIG_NET, X(getsockname))                                          \
    IFDEF(CONFIG_NET, X(getpeername))                                          \
    IFDEF(CONFIG_NET, X(sendto))                                               \
    IFDEF(CONFIG_NET, X(recvfrom))                                             \
    IFDEF(CONFIG_NET, X(setsockopt))                                           \
    IFDEF(CONFIG_NET, X(getsockopt))                                           \
    IFDEF(CONFIG_NET, X(shutdown))                                             \
    IFDEF(CONFIG_NET, X(sendmsg))                                              \
    IFDEF(CONFIG_NET, X(recvmsg))                                              \
    IFDEF(CONFIG_NET, X(accept4))                                              \
    X(getrandom)

#ifndef __ASSEMBLER__

#include <asm/trap.h>

// clang-format off
#define __SC_DECL1(t1, a1)      t1 a1
#define __SC_DECL2(t2, a2, ...) t2 a2, __SC_DECL1(__VA_ARGS__)
#define __SC_DECL3(t3, a3, ...) t3 a3, __SC_DECL2(__VA_ARGS__)
#define __SC_DECL4(t4, a4, ...) t4 a4, __SC_DECL3(__VA_ARGS__)
#define __SC_DECL5(t5, a5, ...) t5 a5, __SC_DECL4(__VA_ARGS__)
#define __SC_DECL6(t6, a6, ...) t6 a6, __SC_DECL5(__VA_ARGS__)

#define __SC_ARG1(f, t1, a1)                                                   \
    (t1)syscallarg(f, 0)
#define __SC_ARG2(f, t1, a1, t2, a2)                                           \
    __SC_ARG1(f, t1, a1), (t2)syscallarg(f, 1)
#define __SC_ARG3(f, t1, a1, t2, a2, t3, a3)                                   \
    __SC_ARG2(f, t1, a1, t2, a2), (t3)syscallarg(f, 2)
#define __SC_ARG4(f, t1, a1, t2, a2, t3, a3, t4, a4)                           \
    __SC_ARG3(f, t1, a1, t2, a2, t3, a3), (t4)syscallarg(f, 3)
#define __SC_ARG5(f, t1, a1, t2, a2, t3, a3, t4, a4, t5, a5)                   \
    __SC_ARG4(f, t1, a1, t2, a2, t3, a3, t4, a4), (t5)syscallarg(f, 4)
#define __SC_ARG6(f, t1, a1, t2, a2, t3, a3, t4, a4, t5, a5, t6, a6)           \
    __SC_ARG5(f, t1, a1, t2, a2, t3, a3, t4, a4, t5, a5), (t6)syscallarg(f, 5)

#define __SYSCALL_DEFINE0(name)                                                \
    static inline long __do_sys_##name(void);                                  \
    long sys_##name(struct trap_frame *frame)                                  \
    {                                                                          \
        (void)frame;                                                           \
        return __do_sys_##name();                                              \
    }                                                                          \
    static inline long __do_sys_##name(void)

#define __SYSCALL_DEFINEx(x, name, ...)                                        \
    static inline long __do_sys_##name(__SC_DECL##x(__VA_ARGS__));             \
    long sys_##name(struct trap_frame *frame)                                  \
    {                                                                          \
        return __do_sys_##name(__SC_ARG##x(frame, __VA_ARGS__));               \
    }                                                                          \
    static inline long __do_sys_##name(__SC_DECL##x(__VA_ARGS__))

#define __SYSCALL_DEFINE1(name, ...) __SYSCALL_DEFINEx(1, name, __VA_ARGS__)
#define __SYSCALL_DEFINE2(name, ...) __SYSCALL_DEFINEx(2, name, __VA_ARGS__)
#define __SYSCALL_DEFINE3(name, ...) __SYSCALL_DEFINEx(3, name, __VA_ARGS__)
#define __SYSCALL_DEFINE4(name, ...) __SYSCALL_DEFINEx(4, name, __VA_ARGS__)
#define __SYSCALL_DEFINE5(name, ...) __SYSCALL_DEFINEx(5, name, __VA_ARGS__)
#define __SYSCALL_DEFINE6(name, ...) __SYSCALL_DEFINEx(6, name, __VA_ARGS__)

#define __SYSCALL_NARGS_IMPL(_0, _1, _2, _3, _4, _5, _6, _7, _8, _9, _10, _11, _12, N, ...) N
#define __SYSCALL_NARGS(...) __SYSCALL_NARGS_IMPL(_0, ##__VA_ARGS__, 6, _, 5, _, 4, _, 3, _, 2, _, 1, _, 0)

#define DEFINE_SYSCALL(name, ...)                                              \
    CONCAT(__SYSCALL_DEFINE, __SYSCALL_NARGS(__VA_ARGS__))(name, ##__VA_ARGS__)
// clang-format on

#define __DECLARE_SYSCALL(name) long sys_##name(struct trap_frame *frame);
SYSCALL_LIST(__DECLARE_SYSCALL)
#undef __DECLARE_SYSCALL

long syscall_dispatch(unsigned long nr, struct trap_frame *frame);

#endif

#endif
