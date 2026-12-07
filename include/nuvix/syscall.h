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
    X(getrusage)                                                               \
    X(execve)                                                                  \
    X(nanosleep)                                                               \
    X(clock_gettime)                                                           \
    X(clock_nanosleep)                                                         \
    X(sched_getaffinity)                                                       \
    X(sched_yield)                                                             \
    X(uname)                                                                   \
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
    IFDEF(CONFIG_TRACE_SYSRING, X(syslog))                                     \
    IFDEF(CONFIG_FUTEX, X(futex))                                              \
    IFDEF(CONFIG_FUTEX, X(set_robust_list))                                    \
    IFDEF(CONFIG_FUTEX, X(get_robust_list))                                    \
    X(getrandom)

#ifndef __ASSEMBLER__

struct trap_frame;

#define __DECLARE_SYSCALL(name) long sys_##name(struct trap_frame *frame);
SYSCALL_LIST(__DECLARE_SYSCALL)
#undef __DECLARE_SYSCALL

long syscall_dispatch(unsigned long nr, struct trap_frame *frame);

#endif

#endif
