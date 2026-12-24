#ifndef _NUVIX_NET_SOCK_H
#define _NUVIX_NET_SOCK_H

#include <nuvix/byteorder.h>
#include <nuvix/cleanup.h>
#include <nuvix/ctypes.h>
#include <nuvix/kiov.h>
#include <nuvix/poll.h>
#include <nuvix/refcount.h>
#include <nuvix/socket.h>

#define SOCK_F_REUSEADDR (1U << 0)
#define SOCK_F_BROADCAST (1U << 1)

#define SOCK_BUF_MIN     2048U
#define SOCK_BUF_DEFAULT (64U * 1024U)
#define SOCK_BUF_MAX     (256U * 1024U)

struct sock;
struct wait_queue;

typedef bool (*sock_ready_fn)(const void *ctx);

// clang-format off
struct sock_operations {
    int             (*bind)         (struct sock *sk, const struct sockaddr_storage *addr, socklen_t addrlen);
    int             (*listen)       (struct sock *sk, int backlog);
    struct sock *   (*accept)       (struct sock *sk, unsigned int flags,
                                    struct sockaddr_storage *addr, socklen_t *addrlen);
    int             (*connect)      (struct sock *sk, const struct sockaddr_storage *addr,
                                    socklen_t addrlen, unsigned int flags);
    int             (*getsockname)  (struct sock *sk, struct sockaddr_storage *addr, socklen_t *addrlen);
    int             (*getpeername)  (struct sock *sk, struct sockaddr_storage *addr, socklen_t *addrlen);
    ssize_t         (*sendto)       (struct sock *sk, struct kiov *iov, unsigned int flags,
                                    const struct sockaddr_storage *addr, socklen_t addrlen);
    ssize_t         (*recvfrom)     (struct sock *sk, struct kiov *iov, unsigned int flags,
                                    struct sockaddr_storage *addr, socklen_t *addrlen);
    int             (*setsockopt)   (struct sock *sk, int level, int optname,
                                    const void *optval, socklen_t optlen);
    int             (*getsockopt)   (struct sock *sk, int level, int optname,
                                    void *optval, socklen_t *optlen);
    int             (*shutdown)     (struct sock *sk, int how);
    poll_t          (*poll)         (struct sock *sk, struct poll_table *table);
    void            (*close)        (struct sock *sk);
    void            (*destroy)      (struct sock *sk);
};
// clang-format on

struct sock {
    refcount_t ref;
    const struct sock_operations *ops;
    uint16_t family;
    uint16_t type;
    uint16_t proto;
    uint32_t flags;
    int32_t err;
    uint32_t rcvbuf;
    uint32_t sndbuf;
    uint64_t rcvtimeo;
    uint64_t sndtimeo;
};

void sock_init(struct sock *sk, const struct sock_operations *ops,
               uint16_t family, uint16_t type, uint16_t proto);

struct sock *sock_get(struct sock *sk);
void sock_put(struct sock *sk);
DECLARE_FREE(sock, struct sock *, if (_T) sock_put(_T))

uint64_t sock_deadline(uint64_t timeo);
int sock_wait(struct wait_queue *wq, sock_ready_fn ready, const void *ctx,
              uint64_t deadline);
void sock_addr_set(struct sockaddr_storage *addr, socklen_t *addrlen, __be32 ip,
                   __be16 port);
void sock_sigpipe(unsigned int flags);

#endif /* _NUVIX_NET_SOCK_H */
