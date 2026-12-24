#ifndef _NUVIX_SOCKET_H
#define _NUVIX_SOCKET_H

#include <nuvix/assert.h>
#include <nuvix/compiler.h>
#include <nuvix/ctypes.h>
#include <nuvix/fs.h>
#include <nuvix/netdev.h>

#define AF_UNSPEC      0
#define AF_INET        2

#define SOCK_STREAM    1
#define SOCK_DGRAM     2
#define SOCK_RAW       3
#define SOCK_MAX       11
#define SOCK_TYPE_MASK 0x0fU
#define SOCK_NONBLOCK  O_NONBLOCK
#define SOCK_CLOEXEC   O_CLOEXEC

#define MSG_OOB        0x01
#define MSG_PEEK       0x02
#define MSG_TRUNC      0x20
#define MSG_DONTWAIT   0x40
#define MSG_WAITALL    0x100
#define MSG_NOSIGNAL   0x4000

#define SHUT_RD        0
#define SHUT_WR        1
#define SHUT_RDWR      2

#define SOMAXCONN      128

#define SIOCADDRT      0x890B
#define SIOCDELRT      0x890C
#define SIOCGIFFLAGS   0x8913
#define SIOCSIFFLAGS   0x8914
#define SIOCGIFADDR    0x8915
#define SIOCSIFADDR    0x8916
#define SIOCGIFNETMASK 0x891B
#define SIOCSIFNETMASK 0x891C
#define SIOCGIFMTU     0x8921
#define SIOCSIFMTU     0x8922
#define SIOCGIFHWADDR  0x8927

#define SOCKADDR_MAX   128U

#define SOL_SOCKET     1

#define SO_REUSEADDR   2
#define SO_TYPE        3
#define SO_ERROR       4
#define SO_BROADCAST   6
#define SO_SNDBUF      7
#define SO_RCVBUF      8
#define SO_RCVTIMEO    20
#define SO_SNDTIMEO    21
#define SO_PROTOCOL    38
#define SO_DOMAIN      39

#define RTF_UP         0x0001
#define RTF_GATEWAY    0x0002
#define RTF_HOST       0x0004

typedef uint16_t sa_family_t;
typedef uint32_t socklen_t;

struct sockaddr {
    sa_family_t family;
    uint8_t data[14];
};

struct sockaddr_storage {
    sa_family_t family;
    uint8_t data[SOCKADDR_MAX - sizeof(sa_family_t)];
} __aligned(8);

struct sockaddr_ipv4 {
    sa_family_t family;
    __be16 port;
    __be32 addr;
    uint8_t pad[8];
};

struct netdev_req {
    char name[IFNAMSIZ];
    union {
        struct sockaddr addr;
        int16_t flags;
        int32_t mtu;
        uint64_t pad[3];
    };
};

struct route_req {
    uint64_t pad0;
    struct sockaddr dst;
    struct sockaddr gateway;
    struct sockaddr netmask;
    uint16_t flags;
    uint8_t pad1[30];
    char *dev;
    uint8_t pad2[24];
};

/* ABI Layout Requirements. */
// clang-format off
static_assert(sizeof(struct sockaddr) == 16, "invalid sock_addr layout");
static_assert(sizeof(struct sockaddr_storage) == 128, "invalid sockaddr_storage layout");
static_assert(sizeof(struct sockaddr_ipv4) == 16, "invalid sock_addr_in layout");
static_assert(sizeof(struct netdev_req) == 40, "invalid netif_req layout");
static_assert(sizeof(struct route_req) == 120, "invalid route_req layout");
static_assert(offsetof(struct route_req, dst) == 8, "invalid route_req dst");
static_assert(offsetof(struct route_req, gateway) == 24, "invalid route_req gateway");
static_assert(offsetof(struct route_req, netmask) == 40, "invalid route_req netmask");
static_assert(offsetof(struct route_req, flags) == 56, "invalid route_req flags");
static_assert(offsetof(struct route_req, dev) == 88, "invalid route_req dev");
// clang-format on

#endif /* _NUVIX_SOCKET_H */
