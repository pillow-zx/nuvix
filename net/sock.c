#include <nuvix/alloc.h>
#include <nuvix/atomic.h>
#include <nuvix/byteorder.h>
#include <nuvix/cleanup.h>
#include <nuvix/errno.h>
#include <nuvix/fdtable.h>
#include <nuvix/fs.h>
#include <nuvix/math.h>
#include <nuvix/netdev.h>
#include <nuvix/pid.h>
#include <nuvix/preempt.h>
#include <nuvix/proc.h>
#include <nuvix/signal.h>
#include <nuvix/spinlock.h>
#include <nuvix/stat.h>
#include <nuvix/string.h>
#include <nuvix/syscall.h>
#include <nuvix/task.h>
#include <nuvix/time.h>
#include <nuvix/timer.h>
#include <nuvix/uaccess.h>
#include <nuvix/vfs.h>
#include <nuvix/wait.h>

#include "arp.h"
#include "inet.h"
#include "ipv4.h"
#include "raw.h"
#include "route.h"
#include "sock.h"
#include "tcp.h"
#include "udp.h"
#include "unix.h"

#define SOCKFS_MAGIC 0x534f434bU

static atomic_t sock_ino = ATOMIC_INIT(1);

void sock_init(struct sock *sk, const struct sock_operations *ops,
               uint16_t family, uint16_t type, uint16_t proto)
{
    refcount_set(&sk->ref, 1);
    sk->ops = ops;
    sk->family = family;
    sk->type = type;
    sk->proto = proto;
    sk->flags = 0;
    sk->err = 0;
    sk->rcvbuf = SOCK_BUF_DEFAULT;
    sk->sndbuf = SOCK_BUF_DEFAULT;
    sk->rcvtimeo = 0;
    sk->sndtimeo = 0;
}

struct sock *sock_get(struct sock *sk)
{
    if (sk)
        refcount_inc(&sk->ref);
    return sk;
}

void sock_put(struct sock *sk)
{
    if (!sk || !refcount_dec_and_test(&sk->ref))
        return;

    if (sk->ops->destroy)
        sk->ops->destroy(sk);
    else
        kfree(sk);
}

struct sock_waiter {
    struct timer timer;
    struct task *task;
};

static void sock_wait_timeout(struct timer *timer)
{
    struct sock_waiter *w = container_of(timer, struct sock_waiter, timer);

    sched_wake(w->task);
}

uint64_t sock_deadline(uint64_t timeo)
{
    uint64_t deadline;

    if (!timeo || check_add_overflow(time_read(), timeo, &deadline))
        return UINT64_MAX;
    return deadline;
}

int sock_wait(struct wait_queue *wq, sock_ready_fn ready, const void *ctx,
              uint64_t deadline)
{
    struct sock_waiter waiter;
    struct wait_entry entry;
    unsigned long flags;
    int ret = 0;

    if (deadline == UINT64_MAX)
        return wait_event_interruptible(wq, ready(ctx));

    might_sleep();
    waiter.task = current;
    timer_init(&waiter.timer, current_cpu_id(), sock_wait_timeout);
    timer_start(&waiter.timer, deadline);
    wait_entry_init(&entry);

    for (;;) {
        preempt_disable();
        spin_lock_irqsave(&wq->lock, flags);
        finish_wait_locked(wq, &entry);
        prepare_to_wait_locked(wq, &entry, TASK_INTERRUPTIBLE);
        if (ready(ctx)) {
            finish_wait_locked(wq, &entry);
            break;
        }
        if (signal_pending_state(TASK_INTERRUPTIBLE, current)) {
            finish_wait_locked(wq, &entry);
            ret = -EINTR;
            break;
        }
        if (time_read() >= deadline) {
            finish_wait_locked(wq, &entry);
            ret = -EAGAIN;
            break;
        }
        spin_unlock_irqrestore(&wq->lock, flags);
        sched_park();
    }
    spin_unlock_irqrestore(&wq->lock, flags);
    preempt_enable();
    timer_cancel_sync(&waiter.timer);
    return ret;
}

void sock_addr_set(struct sockaddr_storage *addr, socklen_t *addrlen, __be32 ip,
                   __be16 port)
{
    struct sockaddr_ipv4 *in = (struct sockaddr_ipv4 *)addr;

    memset(in, 0, sizeof(*in));
    in->family = AF_INET;
    in->port = port;
    in->addr = ip;
    if (addrlen)
        *addrlen = sizeof(*in);
}

void sock_sigpipe(unsigned int flags)
{
    siginfo_t info = {0};

    if (flags & MSG_NOSIGNAL)
        return;

    info.si_signo = SIGPIPE;
    info.si_code = SI_USER;
    info.si_pid = task_pid_nr(current, PIDTYPE_TGID);
    send_signal(current->proc, current, &info);
}

static int sock_netdev_ioctl(unsigned int cmd, unsigned long arg)
{
    struct netdev_req req;
    struct netdev *dev;
    char name[IFNAMSIZ];
    struct sockaddr_ipv4 *in;

    if (copy_from_user(&req, (const void *)arg, sizeof(req)))
        return -EFAULT;

    memcpy(name, req.name, IFNAMSIZ - 1);
    name[IFNAMSIZ - 1] = '\0';
    dev = netdev_find(name);
    if (!dev)
        return -ENODEV;

    switch (cmd) {
    case SIOCGIFFLAGS:
        req.flags = (int16_t)READ_ONCE(dev->flags);
        return copy_to_user((void *)arg, &req, sizeof(req)) ? -EFAULT : 0;
    case SIOCSIFFLAGS:
        if (req.flags & IFF_UP)
            netdev_open(dev);
        else
            netdev_stop(dev);
        return 0;
    case SIOCGIFADDR:
        memset(&req.addr, 0, sizeof(req.addr));
        in = (struct sockaddr_ipv4 *)&req.addr;
        in->family = AF_INET;
        in->addr = ipv4dev_addr(dev);
        return copy_to_user((void *)arg, &req, sizeof(req)) ? -EFAULT : 0;
    case SIOCSIFADDR:
        in = (struct sockaddr_ipv4 *)&req.addr;
        if (in->family != AF_INET)
            return -EINVAL;
        return ipv4dev_set_addr(dev, in->addr);
    case SIOCGIFNETMASK:
        memset(&req.addr, 0, sizeof(req.addr));
        in = (struct sockaddr_ipv4 *)&req.addr;
        in->family = AF_INET;
        in->addr = ipv4dev_netmask(dev);
        return copy_to_user((void *)arg, &req, sizeof(req)) ? -EFAULT : 0;
    case SIOCSIFNETMASK:
        in = (struct sockaddr_ipv4 *)&req.addr;
        if (in->family != AF_INET)
            return -EINVAL;
        return ipv4dev_set_netmask(dev, in->addr);
    case SIOCGIFMTU:
        req.mtu = READ_ONCE(dev->mtu);
        return copy_to_user((void *)arg, &req, sizeof(req)) ? -EFAULT : 0;
    case SIOCSIFMTU: {
        int maxmtu =
            (READ_ONCE(dev->flags) & IFF_LOOPBACK) ? 65535 : ETH_MTU_DEFAULT;

        if (req.mtu < 68 || req.mtu > maxmtu)
            return -EINVAL;
        WRITE_ONCE(dev->mtu, (uint16_t)req.mtu);
        return 0;
    }
    case SIOCGIFHWADDR:
        memset(&req.addr, 0, sizeof(req.addr));
        req.addr.family = (READ_ONCE(dev->flags) & IFF_LOOPBACK)
                              ? ARP_HRD_LOOPBACK
                              : ARP_HRD_ETHER;
        memcpy(req.addr.data, dev->mac, ETH_ALEN);
        return copy_to_user((void *)arg, &req, sizeof(req)) ? -EFAULT : 0;
    default:
        return -ENOTTY;
    }
}

static int sock_route_ioctl(unsigned int cmd, unsigned long arg)
{
    struct route_req req;
    struct sockaddr_ipv4 *dst_in;
    struct sockaddr_ipv4 *gw_in;
    struct sockaddr_ipv4 *mask_in;
    struct netdev *dev = NULL;
    __be32 dst;
    __be32 mask;
    __be32 gateway = 0;

    if (copy_from_user(&req, (const void *)arg, sizeof(req)))
        return -EFAULT;

    dst_in = (struct sockaddr_ipv4 *)&req.dst;
    gw_in = (struct sockaddr_ipv4 *)&req.gateway;
    mask_in = (struct sockaddr_ipv4 *)&req.netmask;

    if (dst_in->family != AF_INET)
        return -EINVAL;
    dst = dst_in->addr;

    if (req.flags & RTF_GATEWAY) {
        if (gw_in->family != AF_INET)
            return -EINVAL;
        gateway = gw_in->addr;
    }

    if (req.flags & RTF_HOST)
        mask = htonl(0xffffffffU);
    else if (mask_in->family == AF_INET || mask_in->family == AF_UNSPEC)
        mask = mask_in->addr;
    else
        return -EINVAL;

    if (req.dev) {
        char name[IFNAMSIZ];
        ssize_t n = strncpy_from_user(name, req.dev, sizeof(name));

        if (n < 0)
            return n;
        if ((size_t)n >= sizeof(name))
            return -ENAMETOOLONG;
        dev = netdev_find(name);
        if (!dev)
            return -ENODEV;
    } else if (cmd == SIOCADDRT && gateway) {
        struct routeresult res;

        if (route_lookup(gateway, &res) == 0 && res.type == RT_UNICAST &&
            res.hop == gateway)
            dev = res.dev;
    }

    if (cmd == SIOCADDRT) {
        if (!dev)
            return -ENODEV;
        return route_add(dst, mask, gateway, dev);
    }
    return route_del(dst, mask, gateway, dev);
}

static long socket_ioctl(struct file *file, unsigned int cmd, unsigned long arg)
{
    (void)file;

    switch (cmd) {
    case SIOCGIFFLAGS:
    case SIOCSIFFLAGS:
    case SIOCGIFADDR:
    case SIOCSIFADDR:
    case SIOCGIFNETMASK:
    case SIOCSIFNETMASK:
    case SIOCGIFMTU:
    case SIOCSIFMTU:
    case SIOCGIFHWADDR:
        return sock_netdev_ioctl(cmd, arg);
    case SIOCADDRT:
    case SIOCDELRT:
        return sock_route_ioctl(cmd, arg);
    default:
        return -ENOTTY;
    }
}

static ssize_t socket_read(struct kiocb *iocb, struct kiov *iov)
{
    struct file *file = iocb->file;
    struct sock *sk = file->f_private;
    unsigned int flags =
        (READ_ONCE(file->f_flags) & O_NONBLOCK) ? MSG_DONTWAIT : 0;

    if (!sk->ops->recvfrom)
        return -EOPNOTSUPP;
    return sk->ops->recvfrom(sk, iov, flags, NULL, NULL);
}

static ssize_t socket_write(struct kiocb *iocb, struct kiov *iov)
{
    struct file *file = iocb->file;
    struct sock *sk = file->f_private;
    unsigned int flags =
        (READ_ONCE(file->f_flags) & O_NONBLOCK) ? MSG_DONTWAIT : 0;

    if (!sk->ops->sendto)
        return -EOPNOTSUPP;
    return sk->ops->sendto(sk, iov, flags, NULL, 0);
}

static poll_t socket_poll(struct file *file, struct poll_table *table)
{
    struct sock *sk = file->f_private;

    if (!sk->ops->poll)
        return 0;
    return sk->ops->poll(sk, table);
}

static int socket_release(struct file *file)
{
    struct sock *sk = file->f_private;

    if (sk) {
        if (sk->ops->close)
            sk->ops->close(sk);
        sock_put(sk);
        file->f_private = NULL;
    }
    iput(file->f_inode);
    return 0;
}

static const struct file_operations socket_file_operations = {
    .read = socket_read,
    .write = socket_write,
    .poll = socket_poll,
    .ioctl = socket_ioctl,
    .release = socket_release,
};

static int sock_getattr(struct inode *inode, struct kstat *stat)
{
    mutex_lock(&inode->i_mutex);
    stat->ino = inode->i_ino;
    stat->mode = inode->i_mode;
    stat->nlink = inode->i_nlink;
    stat->size = 0;
    stat->blksize = PAGE_SIZE;
    mutex_unlock(&inode->i_mutex);
    return 0;
}

static const struct inode_operations sock_inode_operations = {
    .getattr = sock_getattr,
};

static const struct super_operations sock_super_operations = {
    .statfs = simple_statfs,
};

static struct super_block sock_sb = {
    .s_magic = SOCKFS_MAGIC,
    .s_ops = &sock_super_operations,
};

static struct file *sock_file_alloc(struct sock *sk, unsigned int flags)
{
    struct inode *inode;
    struct file *file;

    inode = i_alloc(&sock_sb);
    if (!inode)
        return NULL;
    inode->i_ino = atomic_inc_return(&sock_ino);
    inode->i_mode = S_IFSOCK | 0600;
    inode->i_nlink = 1;
    inode->i_ops = &sock_inode_operations;
    inode->i_fops = &socket_file_operations;

    file = kmalloc(sizeof(*file), ALLOC_WAIT | ALLOC_ZERO);
    if (!file) {
        iput(inode);
        return NULL;
    }

    refcount_set(&file->f_count, 1);
    mutex_init(&file->f_pos_lock);
    file->f_flags = O_RDWR | (flags & O_NONBLOCK);
    file->f_mode = FMODE_RDWR | FMODE_STREAM;
    file->f_inode = inode;
    file->f_ops = &socket_file_operations;
    file->f_private = sk;
    return file;
}

static int inet_sock_check(int stype, int protocol)
{
    if (protocol < 0 || protocol >= 256)
        return -EINVAL;

    switch (stype) {
    case SOCK_DGRAM:
        return (protocol == 0 || protocol == IPPROTO_UDP) ? 0
                                                          : -EPROTONOSUPPORT;
    case SOCK_STREAM:
        return (protocol == 0 || protocol == IPPROTO_TCP) ? 0
                                                          : -EPROTONOSUPPORT;
    case SOCK_RAW:
        return (protocol == IPPROTO_IP || protocol == IPPROTO_RAW)
                   ? -EPROTONOSUPPORT
                   : 0;
    default:
        return -ESOCKTNOSUPPORT;
    }
}

static struct sock *inet_sock_create(int stype, int protocol)
{
    struct sock *sk;
    int ret = inet_sock_check(stype, protocol);

    if (ret)
        return ERR_PTR(ret);

    switch (stype) {
    case SOCK_DGRAM:
        sk = udpsock_create();
        break;
    case SOCK_STREAM:
        sk = tcpsock_create();
        break;
    case SOCK_RAW:
        sk = rawsock_create(protocol);
        break;
    default:
        return ERR_PTR(-ESOCKTNOSUPPORT);
    }
    return sk ? sk : ERR_PTR(-ENOMEM);
}

static struct sock *unix_sock_create(int stype, int protocol)
{
    if (protocol != 0 && protocol != AF_UNIX)
        return ERR_PTR(-EPROTONOSUPPORT);
    return unixsock_create(stype);
}

DEFINE_SYSCALL(socket, int, domain, int, type, int, protocol)
{
    struct fdtable *fdt = current->fdtable;
    struct sock *sk __free(sock) = NULL;
    struct sock *created;
    struct file *file;
    unsigned int flags = type & ~SOCK_TYPE_MASK;
    int stype = type & SOCK_TYPE_MASK;
    int fd;

    if (flags & ~(SOCK_NONBLOCK | SOCK_CLOEXEC))
        return -EINVAL;
    if (stype <= 0 || stype >= SOCK_MAX)
        return -EINVAL;

    switch (domain) {
    case AF_UNIX:
        created = unix_sock_create(stype, protocol);
        break;
    case AF_INET:
        created = inet_sock_create(stype, protocol);
        break;
    default:
        return -EAFNOSUPPORT;
    }

    if (IS_ERR(created))
        return PTR_ERR(created);
    sk = created;

    fd = fd_alloc(fdt);
    if (fd < 0) {
        if (sk->ops->close)
            sk->ops->close(sk);
        return fd;
    }

    file = sock_file_alloc(sk, flags);
    if (!file) {
        fd_release(fdt, fd);
        if (sk->ops->close)
            sk->ops->close(sk);
        return -ENOMEM;
    }

    keep(sk);
    fd_install(fdt, fd, file, flags & SOCK_CLOEXEC);
    return fd;
}

DEFINE_SYSCALL(socketpair, int, domain, int, type, int, protocol, int *,
               usockvec)
{
    struct fdtable *fdt = current->fdtable;
    struct sock *pair[2] = {NULL, NULL};
    struct file *file0 __free(fput) = NULL;
    struct file *file1 __free(fput) = NULL;
    unsigned int flags = type & ~SOCK_TYPE_MASK;
    int stype = type & SOCK_TYPE_MASK;
    int fd[2];
    int ret;

    if (flags & ~(SOCK_NONBLOCK | SOCK_CLOEXEC))
        return -EINVAL;
    if (stype <= 0 || stype >= SOCK_MAX)
        return -EINVAL;

    switch (domain) {
    case AF_UNIX:
        if (protocol != 0 && protocol != AF_UNIX)
            return -EPROTONOSUPPORT;
        ret = unixsock_pair(stype, pair);
        if (ret)
            return ret;
        break;
    case AF_INET:
        ret = inet_sock_check(stype, protocol);
        return ret ? ret : -EOPNOTSUPP;
    default:
        return -EAFNOSUPPORT;
    }

    file0 = sock_file_alloc(pair[0], flags);
    if (!file0) {
        ret = -ENOMEM;
        goto fail_sock;
    }
    pair[0] = NULL;

    file1 = sock_file_alloc(pair[1], flags);
    if (!file1) {
        ret = -ENOMEM;
        goto fail_sock;
    }
    pair[1] = NULL;

    fd[0] = fd_alloc(fdt);
    if (fd[0] < 0)
        return fd[0];

    fd[1] = fd_alloc(fdt);
    if (fd[1] < 0) {
        fd_release(fdt, fd[0]);
        return fd[1];
    }

    if (copy_to_user(usockvec, fd, sizeof(fd))) {
        fd_release(fdt, fd[0]);
        fd_release(fdt, fd[1]);
        return -EFAULT;
    }

    fd_install(fdt, fd[0], move(file0), flags & SOCK_CLOEXEC);
    fd_install(fdt, fd[1], move(file1), flags & SOCK_CLOEXEC);
    return 0;

fail_sock:
    for (int i = 0; i < 2; ++i) {
        if (pair[i]) {
            if (pair[i]->ops->close)
                pair[i]->ops->close(pair[i]);
            sock_put(pair[i]);
        }
    }
    return ret;
}

static struct sock *sock_from_fd(unsigned int fd, struct file **out)
{
    struct file *file = fd_open(current->fdtable, fd);

    if (!file)
        return ERR_PTR(-EBADF);
    if (file->f_ops != &socket_file_operations) {
        fput(file);
        return ERR_PTR(-ENOTSOCK);
    }
    *out = file;
    return file->f_private;
}

static int sock_copy_addr_in(const struct sockaddr *uaddr, socklen_t addrlen,
                             struct sockaddr_storage *out)
{
    if ((int)addrlen < 0 || addrlen > sizeof(*out))
        return -EINVAL;
    memset(out, 0, sizeof(*out));
    if (addrlen && (!uaddr || copy_from_user(out, uaddr, addrlen)))
        return -EFAULT;
    return 0;
}

static int sock_get_addrlen(const socklen_t *uaddrlen, int *out)
{
    int len;

    if (!uaddrlen || copy_from_user(&len, uaddrlen, sizeof(len)))
        return -EFAULT;
    if (len < 0)
        return -EINVAL;
    *out = len;
    return 0;
}

static int sock_put_addr_out(const struct sockaddr_storage *in, socklen_t total,
                             struct sockaddr *uaddr, socklen_t *uaddrlen,
                             int len)
{
    size_t copy = MIN_T(size_t, (size_t)len, (size_t)total);

    if (copy && (!uaddr || copy_to_user(uaddr, in, copy)))
        return -EFAULT;
    if (copy_to_user(uaddrlen, &total, sizeof(total)))
        return -EFAULT;
    return 0;
}

static int sock_copy_addr_out(const struct sockaddr_storage *in,
                              socklen_t total, struct sockaddr *uaddr,
                              socklen_t *uaddrlen)
{
    int len;
    int ret = sock_get_addrlen(uaddrlen, &len);

    if (ret)
        return ret;
    return sock_put_addr_out(in, total, uaddr, uaddrlen, len);
}

DEFINE_SYSCALL(bind, unsigned int, fd, const struct sockaddr *, uaddr,
               socklen_t, addrlen)
{
    struct file *file __free(fput) = NULL;
    struct sock *sk = sock_from_fd(fd, &file);
    struct sockaddr_storage addr;
    int ret;

    if (IS_ERR(sk))
        return PTR_ERR(sk);
    ret = sock_copy_addr_in(uaddr, addrlen, &addr);
    if (ret)
        return ret;
    if (!sk->ops->bind)
        return -EOPNOTSUPP;
    return sk->ops->bind(sk, &addr, addrlen);
}

DEFINE_SYSCALL(listen, unsigned int, fd, int, backlog)
{
    struct file *file __free(fput) = NULL;
    struct sock *sk = sock_from_fd(fd, &file);

    if (IS_ERR(sk))
        return PTR_ERR(sk);
    if (!sk->ops->listen)
        return -EOPNOTSUPP;
    if ((unsigned int)backlog > SOMAXCONN)
        backlog = SOMAXCONN;
    return sk->ops->listen(sk, backlog);
}

static int sock_do_accept(unsigned int fd, struct sockaddr *uaddr,
                          socklen_t *uaddrlen, unsigned int flags)
{
    struct fdtable *fdt = current->fdtable;
    struct file *file __free(fput) = NULL;
    struct sock *sk = sock_from_fd(fd, &file);
    struct sock *nsk __free(sock) = NULL;
    struct sock *created;
    struct file *newfile;
    struct sockaddr_storage peer = {0};
    socklen_t peerlen = 0;
    unsigned int aflags;
    int alen = 0;
    int newfd;

    if (flags & ~(SOCK_NONBLOCK | SOCK_CLOEXEC))
        return -EINVAL;
    if (IS_ERR(sk))
        return PTR_ERR(sk);
    if (uaddr) {
        int err = sock_get_addrlen(uaddrlen, &alen);

        if (err)
            return err;
    }
    if (!sk->ops->accept)
        return -EOPNOTSUPP;

    aflags = (READ_ONCE(file->f_flags) & O_NONBLOCK) ? MSG_DONTWAIT : 0;
    created = sk->ops->accept(sk, aflags, uaddr ? &peer : NULL,
                              uaddr ? &peerlen : NULL);
    if (IS_ERR(created))
        return PTR_ERR(created);
    nsk = created;

    if (uaddr) {
        int err = sock_put_addr_out(&peer, peerlen, uaddr, uaddrlen, alen);

        if (err) {
            if (nsk->ops->close)
                nsk->ops->close(nsk);
            return err;
        }
    }

    newfd = fd_alloc(fdt);
    if (newfd < 0) {
        if (nsk->ops->close)
            nsk->ops->close(nsk);
        return newfd;
    }

    newfile = sock_file_alloc(nsk, flags);
    if (!newfile) {
        fd_release(fdt, newfd);
        if (nsk->ops->close)
            nsk->ops->close(nsk);
        return -ENOMEM;
    }

    keep(nsk);
    fd_install(fdt, newfd, newfile, flags & SOCK_CLOEXEC);
    return newfd;
}

DEFINE_SYSCALL(accept, unsigned int, fd, struct sockaddr *, uaddr, socklen_t *,
               uaddrlen)
{
    return sock_do_accept(fd, uaddr, uaddrlen, 0);
}

DEFINE_SYSCALL(accept4, unsigned int, fd, struct sockaddr *, uaddr, socklen_t *,
               uaddrlen, unsigned int, flags)
{
    return sock_do_accept(fd, uaddr, uaddrlen, flags);
}

DEFINE_SYSCALL(connect, unsigned int, fd, const struct sockaddr *, uaddr,
               socklen_t, addrlen)
{
    struct file *file __free(fput) = NULL;
    struct sock *sk = sock_from_fd(fd, &file);
    struct sockaddr_storage addr;
    unsigned int flags;
    int ret;

    if (IS_ERR(sk))
        return PTR_ERR(sk);
    ret = sock_copy_addr_in(uaddr, addrlen, &addr);
    if (ret)
        return ret;
    if (!sk->ops->connect)
        return -EOPNOTSUPP;
    flags = (READ_ONCE(file->f_flags) & O_NONBLOCK) ? MSG_DONTWAIT : 0;
    return sk->ops->connect(sk, &addr, addrlen, flags);
}

DEFINE_SYSCALL(shutdown, unsigned int, fd, int, how)
{
    struct file *file __free(fput) = NULL;
    struct sock *sk = sock_from_fd(fd, &file);

    if (IS_ERR(sk))
        return PTR_ERR(sk);
    if (how < SHUT_RD || how > SHUT_RDWR)
        return -EINVAL;
    if (!sk->ops->shutdown)
        return -EOPNOTSUPP;
    return sk->ops->shutdown(sk, how);
}

DEFINE_SYSCALL(getsockname, unsigned int, fd, struct sockaddr *, uaddr,
               socklen_t *, uaddrlen)
{
    struct file *file __free(fput) = NULL;
    struct sock *sk = sock_from_fd(fd, &file);
    struct sockaddr_storage addr = {0};
    socklen_t addrlen = 0;
    int ret;

    if (IS_ERR(sk))
        return PTR_ERR(sk);
    if (!sk->ops->getsockname)
        return -EOPNOTSUPP;
    ret = sk->ops->getsockname(sk, &addr, &addrlen);
    if (ret)
        return ret;
    return sock_copy_addr_out(&addr, addrlen, uaddr, uaddrlen);
}

DEFINE_SYSCALL(getpeername, unsigned int, fd, struct sockaddr *, uaddr,
               socklen_t *, uaddrlen)
{
    struct file *file __free(fput) = NULL;
    struct sock *sk = sock_from_fd(fd, &file);
    struct sockaddr_storage addr = {0};
    socklen_t addrlen = 0;
    int ret;

    if (IS_ERR(sk))
        return PTR_ERR(sk);
    if (!sk->ops->getpeername)
        return -EOPNOTSUPP;
    ret = sk->ops->getpeername(sk, &addr, &addrlen);
    if (ret)
        return ret;
    return sock_copy_addr_out(&addr, addrlen, uaddr, uaddrlen);
}

DEFINE_SYSCALL(sendto, unsigned int, fd, const void *, ubuf, size_t, len,
               unsigned int, flags, const struct sockaddr *, uaddr, socklen_t,
               addrlen)
{
    struct file *file __free(fput) = NULL;
    struct sock *sk = sock_from_fd(fd, &file);
    struct sockaddr_storage addr;
    const struct sockaddr_storage *dst = NULL;
    socklen_t dstlen = 0;
    struct iovec vec = {.iov_base = (void *)ubuf, .iov_len = len};
    struct kiov iov;
    int ret;

    if (IS_ERR(sk))
        return PTR_ERR(sk);
    if (len && !access_ok(ubuf, len))
        return -EFAULT;
    if (uaddr) {
        ret = sock_copy_addr_in(uaddr, addrlen, &addr);
        if (ret)
            return ret;
        if (addrlen) {
            dst = &addr;
            dstlen = addrlen;
        }
    }
    if (!sk->ops->sendto)
        return -EOPNOTSUPP;
    if (READ_ONCE(file->f_flags) & O_NONBLOCK)
        flags |= MSG_DONTWAIT;

    kiov_init(&iov, &vec, 1, len, true);
    return sk->ops->sendto(sk, &iov, flags, dst, dstlen);
}

DEFINE_SYSCALL(recvfrom, unsigned int, fd, void *, ubuf, size_t, len,
               unsigned int, flags, struct sockaddr *, uaddr, socklen_t *,
               uaddrlen)
{
    struct file *file __free(fput) = NULL;
    struct sock *sk = sock_from_fd(fd, &file);
    struct sockaddr_storage src = {0};
    socklen_t srclen = 0;
    struct iovec vec = {.iov_base = ubuf, .iov_len = len};
    struct kiov iov;
    int alen = 0;
    ssize_t ret;

    if (IS_ERR(sk))
        return PTR_ERR(sk);
    if (len && !access_ok(ubuf, len))
        return -EFAULT;
    if (uaddr) {
        int err = sock_get_addrlen(uaddrlen, &alen);

        if (err)
            return err;
    }
    if (!sk->ops->recvfrom)
        return -EOPNOTSUPP;
    if (READ_ONCE(file->f_flags) & O_NONBLOCK)
        flags |= MSG_DONTWAIT;

    kiov_init(&iov, &vec, 1, len, true);
    ret = sk->ops->recvfrom(sk, &iov, flags, uaddr ? &src : NULL,
                            uaddr ? &srclen : NULL);
    if (ret < 0)
        return ret;
    if (uaddr) {
        int err = sock_put_addr_out(&src, srclen, uaddr, uaddrlen, alen);

        if (err)
            return err;
    }
    return ret;
}

DEFINE_SYSCALL(sendmsg, unsigned int, fd, const struct msghdr *, umsg,
               unsigned int, flags)
{
    struct file *file __free(fput) = NULL;
    struct sock *sk = sock_from_fd(fd, &file);
    struct msghdr msg;
    struct sockaddr_storage addr;
    const struct sockaddr_storage *dst = NULL;
    socklen_t dstlen = 0;
    struct iovec fast[KIOV_FASTIOV];
    struct iovec *vec __free(kfree) = NULL;
    struct kiov iov;
    int ret;

    if (IS_ERR(sk))
        return PTR_ERR(sk);
    if (!umsg || copy_from_user(&msg, umsg, sizeof(msg)))
        return -EFAULT;
    if (msg.msg_controllen)
        return msg.msg_control ? -EOPNOTSUPP : -EFAULT;
    if (msg.msg_name && msg.msg_namelen) {
        ret = sock_copy_addr_in(msg.msg_name, msg.msg_namelen, &addr);
        if (ret)
            return ret;
        dst = &addr;
        dstlen = msg.msg_namelen;
    }
    if (msg.msg_iovlen > UIO_MAXIOV)
        return -EMSGSIZE;
    ret = kiov_import(msg.msg_iov, msg.msg_iovlen, fast, ARRLEN(fast), &vec,
                      &iov);
    if (ret)
        return ret;
    if (!sk->ops->sendto)
        return -EOPNOTSUPP;
    if (READ_ONCE(file->f_flags) & O_NONBLOCK)
        flags |= MSG_DONTWAIT;

    return sk->ops->sendto(sk, &iov, flags, dst, dstlen);
}

DEFINE_SYSCALL(recvmsg, unsigned int, fd, struct msghdr *, umsg, unsigned int,
               flags)
{
    struct file *file __free(fput) = NULL;
    struct sock *sk = sock_from_fd(fd, &file);
    struct msghdr msg;
    struct sockaddr_storage src = {0};
    socklen_t srclen = 0;
    struct iovec fast[KIOV_FASTIOV];
    struct iovec *vec __free(kfree) = NULL;
    struct kiov iov;
    unsigned int kflags;
    unsigned int out_flags = 0;
    size_t controllen = 0;
    size_t iov_cap;
    int alen = 0;
    ssize_t ret;

    if (IS_ERR(sk))
        return PTR_ERR(sk);
    if (!umsg || copy_from_user(&msg, umsg, sizeof(msg)))
        return -EFAULT;
    if (msg.msg_name) {
        alen = msg.msg_namelen;
        if (alen < 0)
            return -EINVAL;
    }
    if (msg.msg_iovlen > UIO_MAXIOV)
        return -EMSGSIZE;
    ret = kiov_import(msg.msg_iov, msg.msg_iovlen, fast, ARRLEN(fast), &vec,
                      &iov);
    if (ret)
        return ret;
    if (!sk->ops->recvfrom)
        return -EOPNOTSUPP;

    iov_cap = iov.count;
    kflags = flags;
    if (READ_ONCE(file->f_flags) & O_NONBLOCK)
        kflags |= MSG_DONTWAIT;
    if (sk->type == SOCK_DGRAM || sk->type == SOCK_RAW)
        kflags |= MSG_TRUNC;

    ret = sk->ops->recvfrom(sk, &iov, kflags, msg.msg_name ? &src : NULL,
                            msg.msg_name ? &srclen : NULL);
    if (ret < 0)
        return ret;

    if ((sk->type == SOCK_DGRAM || sk->type == SOCK_RAW) &&
        (size_t)ret > iov_cap) {
        out_flags |= MSG_TRUNC;
        if (!(flags & MSG_TRUNC))
            ret = iov_cap;
    }

    if (msg.msg_name) {
        size_t copy = MIN_T(size_t, alen, srclen);

        if (copy && copy_to_user(msg.msg_name, &src, copy))
            return -EFAULT;
        if (copy_to_user(&umsg->msg_namelen, &srclen, sizeof(srclen)))
            return -EFAULT;
    }
    if (copy_to_user(&umsg->msg_controllen, &controllen, sizeof(controllen)) ||
        copy_to_user(&umsg->msg_flags, &out_flags, sizeof(out_flags)))
        return -EFAULT;
    return ret;
}

static int sock_get_opt_int(const void *uoptval, socklen_t optlen, int *out)
{
    if (optlen < sizeof(*out))
        return -EINVAL;
    if (!uoptval || copy_from_user(out, uoptval, sizeof(*out)))
        return -EFAULT;
    return 0;
}

static int sock_get_opt_timeo(const void *uoptval, socklen_t optlen,
                              uint64_t *out)
{
    struct timeval tv;
    struct timespec64 ts;
    uint64_t ticks;
    int ret;

    if (optlen < sizeof(tv))
        return -EINVAL;
    if (!uoptval || copy_from_user(&tv, uoptval, sizeof(tv)))
        return -EFAULT;
    if (tv.tv_usec < 0 || tv.tv_usec >= (int64_t)USEC_PER_SEC)
        return -EDOM;
    if (tv.tv_sec < 0 || (tv.tv_sec == 0 && tv.tv_usec == 0)) {
        *out = 0;
        return 0;
    }

    ts.tv_sec = tv.tv_sec;
    ts.tv_nsec = tv.tv_usec * (int64_t)NSEC_PER_USEC;
    ret = time_ticks_from_timespec(&ts, &ticks);
    if (ret == -EOVERFLOW)
        ticks = UINT64_MAX;
    else if (ret)
        return ret;
    if (!ticks)
        ticks = 1;
    *out = ticks;
    return 0;
}

static int sock_put_opt(const void *src, size_t size, void *uoptval,
                        socklen_t *uoptlen, int len)
{
    socklen_t copy = MIN_T(size_t, len, size);

    if (copy && (!uoptval || copy_to_user(uoptval, src, copy)))
        return -EFAULT;
    if (copy_to_user(uoptlen, &copy, sizeof(copy)))
        return -EFAULT;
    return 0;
}

static int sock_set_buf(uint32_t *slot, const void *uoptval, socklen_t optlen)
{
    int val;
    uint32_t sz;
    int ret = sock_get_opt_int(uoptval, optlen, &val);

    if (ret)
        return ret;

    if (val <= 0) {
        sz = SOCK_BUF_MIN;
    } else {
        uint64_t doubled = (unsigned int)val * 2ULL;

        sz = MIN_T(uint64_t, MAX_T(uint64_t, doubled, SOCK_BUF_MIN),
                   SOCK_BUF_MAX);
    }
    store_relaxed(slot, sz);
    return 0;
}

static int sock_setsockopt_common(struct sock *sk, int optname,
                                  const void *uoptval, socklen_t optlen)
{
    int val;
    uint64_t ticks;
    int ret;

    switch (optname) {
    case SO_REUSEADDR:
        ret = sock_get_opt_int(uoptval, optlen, &val);
        if (ret)
            return ret;
        if (val)
            fetch_or(&sk->flags, SOCK_F_REUSEADDR);
        else
            fetch_and(&sk->flags, ~SOCK_F_REUSEADDR);
        return 0;
    case SO_BROADCAST:
        ret = sock_get_opt_int(uoptval, optlen, &val);
        if (ret)
            return ret;
        if (val)
            fetch_or(&sk->flags, SOCK_F_BROADCAST);
        else
            fetch_and(&sk->flags, ~SOCK_F_BROADCAST);
        return 0;
    case SO_RCVBUF:
        return sock_set_buf(&sk->rcvbuf, uoptval, optlen);
    case SO_SNDBUF:
        return sock_set_buf(&sk->sndbuf, uoptval, optlen);
    case SO_RCVTIMEO:
        ret = sock_get_opt_timeo(uoptval, optlen, &ticks);
        if (ret)
            return ret;
        store_relaxed(&sk->rcvtimeo, ticks);
        return 0;
    case SO_SNDTIMEO:
        ret = sock_get_opt_timeo(uoptval, optlen, &ticks);
        if (ret)
            return ret;
        store_relaxed(&sk->sndtimeo, ticks);
        return 0;
    default:
        return -ENOPROTOOPT;
    }
}

static int sock_getsockopt_common(struct sock *sk, int optname, void *uoptval,
                                  socklen_t *uoptlen, int len)
{
    int val;
    uint64_t ticks;
    struct timeval tv = {0};

    switch (optname) {
    case SO_REUSEADDR:
        val = (load_relaxed(&sk->flags) & SOCK_F_REUSEADDR) ? 1 : 0;
        return sock_put_opt(&val, sizeof(val), uoptval, uoptlen, len);
    case SO_BROADCAST:
        val = (load_relaxed(&sk->flags) & SOCK_F_BROADCAST) ? 1 : 0;
        return sock_put_opt(&val, sizeof(val), uoptval, uoptlen, len);
    case SO_TYPE:
        val = sk->type;
        return sock_put_opt(&val, sizeof(val), uoptval, uoptlen, len);
    case SO_DOMAIN:
        val = sk->family;
        return sock_put_opt(&val, sizeof(val), uoptval, uoptlen, len);
    case SO_PROTOCOL:
        val = sk->proto;
        return sock_put_opt(&val, sizeof(val), uoptval, uoptlen, len);
    case SO_ERROR:
        val = xchg(&sk->err, 0);
        return sock_put_opt(&val, sizeof(val), uoptval, uoptlen, len);
    case SO_RCVBUF:
        val = (int)load_relaxed(&sk->rcvbuf);
        return sock_put_opt(&val, sizeof(val), uoptval, uoptlen, len);
    case SO_SNDBUF:
        val = (int)load_relaxed(&sk->sndbuf);
        return sock_put_opt(&val, sizeof(val), uoptval, uoptlen, len);
    case SO_RCVTIMEO:
        ticks = load_relaxed(&sk->rcvtimeo);
        if (ticks)
            time_timeval_from_ticks(ticks, &tv);
        return sock_put_opt(&tv, sizeof(tv), uoptval, uoptlen, len);
    case SO_SNDTIMEO:
        ticks = load_relaxed(&sk->sndtimeo);
        if (ticks)
            time_timeval_from_ticks(ticks, &tv);
        return sock_put_opt(&tv, sizeof(tv), uoptval, uoptlen, len);
    default:
        return -ENOPROTOOPT;
    }
}

DEFINE_SYSCALL(setsockopt, unsigned int, fd, int, level, int, optname,
               const void *, uoptval, socklen_t, optlen)
{
    struct file *file __free(fput) = NULL;
    struct sock *sk = sock_from_fd(fd, &file);

    if (IS_ERR(sk))
        return PTR_ERR(sk);
    if ((int)optlen < 0)
        return -EINVAL;
    if (level == SOL_SOCKET)
        return sock_setsockopt_common(sk, optname, uoptval, optlen);
    if (sk->ops->setsockopt)
        return sk->ops->setsockopt(sk, level, optname, uoptval, optlen);
    return -ENOPROTOOPT;
}

DEFINE_SYSCALL(getsockopt, unsigned int, fd, int, level, int, optname, void *,
               uoptval, socklen_t *, uoptlen)
{
    struct file *file __free(fput) = NULL;
    struct sock *sk = sock_from_fd(fd, &file);
    int len;
    int ret;

    if (IS_ERR(sk))
        return PTR_ERR(sk);
    ret = sock_get_addrlen(uoptlen, &len);
    if (ret)
        return ret;
    if (level == SOL_SOCKET)
        return sock_getsockopt_common(sk, optname, uoptval, uoptlen, len);
    if (sk->ops->getsockopt)
        return sk->ops->getsockopt(sk, level, optname, uoptval, uoptlen);
    return -ENOPROTOOPT;
}
