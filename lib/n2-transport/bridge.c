#define _GNU_SOURCE
#include "bridge.h"
#include <arpa/inet.h>
#include <errno.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#include <usrsctp.h>
#include <rte_eal.h>
#include <rte_errno.h>
#include <rte_memzone.h>
#include <rte_memory.h>
#define XIO_PACKETIO_OPTIONAL
#include "../../NFs/xio/packetio.h"

#define N2_MAGIC 0x4e325331U
#define N2_VERSION 4U
#define N2_CLOSED (UINT64_C(1) << 63)
#define N2_MTU 1500U
#define N2_MAX_PDU (256U * 1024U)

/* Coordinate endpoint lifetime. X-IO owns packet delivery. */
struct n2_shared {
    uint32_t magic, version;
    uint64_t epoch, owner[2], startup_lock;
    uint32_t ready;
};
struct n2_endpoint {
    struct n2_shared *shared;
    struct xio_sctp_endpoint *xio;
    uint64_t epoch, owner, peer_owner, last_tick, last_liveness;
    uint32_t local[4], peer[4];
    unsigned nlocal, npeer, side;
    uint16_t port;
    uint8_t dscp;
    struct socket *listener, *dial;
    int closed;
};
/* One N2 endpoint per NF process; all stack calls serialized by Go's mutex.
 * EAL belongs to X-IO/ONVM and is never initialized or destroyed here. */
static struct n2_endpoint *endpoint;
extern int l25_sctp_register_ipv4(uint32_t);
extern void l25_sctp_iterator_poll(void);
extern void l25_sctp_input(const void *, size_t);

static uint64_t now_ms(void) {
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (uint64_t)t.tv_sec * 1000 + t.tv_nsec / 1000000;
}
static int alive(uint64_t owner) {
    if (!owner || (owner & N2_CLOSED)) return 0;
    return kill((pid_t)(uint32_t)owner, 0) == 0 || errno != ESRCH;
}
static int contains(const uint32_t *list, unsigned count, uint32_t ip) {
    for (unsigned i = 0; i < count; i++) if (list[i] == ip) return 1;
    return 0;
}
static uint16_t checksum(const uint8_t *p) {
    uint32_t sum = 0;
    for (unsigned i = 0; i < 20; i += 2) sum += (p[i] << 8) | p[i+1];
    while (sum >> 16) sum = (sum & 0xffff) + (sum >> 16);
    return (uint16_t)~sum;
}
void n2_wake(struct n2_endpoint *ep) {
    xio_sctp_wake(ep->xio);
}
void n2_wait(struct n2_endpoint *ep, unsigned us) {
    xio_sctp_wait(ep->xio, us);
}
int l25_n2_ip_output(const void *data, size_t length) {
    struct n2_endpoint *ep = endpoint;
    uint8_t p[N2_MTU];
    uint32_t src, dst;
    if (!ep || ep->closed) return ENETDOWN;
    if (length < 36 || length > sizeof(p)) return EMSGSIZE;
    memcpy(p, data, length);
    memcpy(&src, p+12, 4); memcpy(&dst, p+16, 4);
    if (p[0] != 0x45 || p[9] != 132 ||
        !contains(ep->local, ep->nlocal, src) || !contains(ep->peer, ep->npeer, dst)) return EHOSTUNREACH;
    p[1] = (ep->dscp << 2) | (p[1] & 3);
    p[10] = p[11] = 0;
    uint16_t sum = checksum(p);
    p[10] = sum >> 8; p[11] = sum & 255;
    int rc = xio_sctp_send(ep->xio, p, length);
    return rc < 0 ? -rc : 0;
}

static int set_option(struct socket *s, int level, int option, const void *value, socklen_t length) {
    int rc = usrsctp_setsockopt(s, level, option, value, length);
    if (rc) fprintf(stderr, "N2 SCTP option %d/%d failed: %s\n", level, option, strerror(errno));
    return rc;
}
static struct socket *new_socket(struct n2_endpoint *ep) {
    struct socket *s = usrsctp_socket(AF_INET, SOCK_STREAM, IPPROTO_SCTP, NULL, NULL, 0, NULL);
    if (!s) return NULL;
    int one = 1, buffer = 4 * 1024 * 1024;
    uint32_t partial = N2_MAX_PDU + 1;
    struct sctp_initmsg init = {.sinit_num_ostreams=2, .sinit_max_instreams=2, .sinit_max_attempts=4};
    struct sctp_event ev = {.se_assoc_id=SCTP_ALL_ASSOC, .se_on=1};
    struct sctp_paddrparams path = {0};
    path.spp_address.ss_family = AF_INET;
    path.spp_flags = SPP_PMTUD_DISABLE;
    /* usrsctp socket API counts SCTP payload, excluding IPv4/common header. */
    path.spp_pathmtu = N2_MTU - 20 - 12;
    if (usrsctp_set_non_blocking(s, 1) ||
        set_option(s, IPPROTO_SCTP, SCTP_INITMSG, &init, sizeof(init)) ||
        set_option(s, IPPROTO_SCTP, SCTP_NODELAY, &one, sizeof(one)) ||
        set_option(s, IPPROTO_SCTP, SCTP_RECVRCVINFO, &one, sizeof(one)) ||
        set_option(s, SOL_SOCKET, SO_RCVBUF, &buffer, sizeof(buffer)) ||
        set_option(s, SOL_SOCKET, SO_SNDBUF, &buffer, sizeof(buffer)) ||
        set_option(s, IPPROTO_SCTP, SCTP_PARTIAL_DELIVERY_POINT, &partial, sizeof(partial)) ||
        set_option(s, IPPROTO_SCTP, SCTP_PEER_ADDR_PARAMS, &path, sizeof(path))) goto fail;
    ev.se_type = SCTP_ASSOC_CHANGE;
    if (set_option(s, IPPROTO_SCTP, SCTP_EVENT, &ev, sizeof(ev))) goto fail;
    ev.se_type = SCTP_SHUTDOWN_EVENT;
    if (set_option(s, IPPROTO_SCTP, SCTP_EVENT, &ev, sizeof(ev))) goto fail;
    struct sockaddr_in addresses[4] = {0};
    for (unsigned i=0; i<ep->nlocal; i++) {
        addresses[i].sin_family = AF_INET;
        addresses[i].sin_addr.s_addr = ep->local[i];
        addresses[i].sin_port = htons(ep->port);
    }
    if (usrsctp_bindx(s, (struct sockaddr *)addresses, ep->nlocal, SCTP_BINDX_ADD_ADDR)) { fprintf(stderr,"N2 bindx: %s\n",strerror(errno)); goto fail; }
    return s;
fail: {
        int saved = errno;
        usrsctp_close(s); errno = saved; return NULL;
    }
}
int n2_open_xio(const char *name, int server, const uint32_t *local, unsigned nlocal,
            const uint32_t *peer, unsigned npeer, uint16_t port, uint8_t dscp,
            uint16_t peer_service, struct n2_endpoint **out) {
    if (endpoint || !name || strlen(name)>16 || !*name || !local || !peer || !out ||
        !nlocal || nlocal>4 || !npeer || npeer>4 || !port || dscp>63 ||
        !peer_service || peer_service>=32) return -EINVAL;
    if (!xio_sctp_runtime_ready || !xio_sctp_open ||
        !xio_sctp_send || !xio_sctp_receive || !xio_sctp_wait ||
        !xio_sctp_wake || !xio_sctp_close) return -ENOTSUP;
    if (!xio_sctp_runtime_ready()) return -ENODEV;
    if (rte_eal_process_type() != RTE_PROC_SECONDARY && rte_eal_process_type() != RTE_PROC_PRIMARY) return -ENODEV;
    const struct rte_memzone *mz = rte_memzone_lookup(name);
    if (!mz && server) {
        mz = rte_memzone_reserve_aligned(name, sizeof(struct n2_shared), SOCKET_ID_ANY, 0, 64);
        if (!mz) return -rte_errno;
        struct n2_shared *s = mz->addr;
        memset(s, 0, sizeof(*s)); s->version=N2_VERSION;
        __atomic_store_n(&s->magic,N2_MAGIC,__ATOMIC_RELEASE);
    }
    if (!mz) return -ENOENT;
    struct n2_shared *s = mz->addr;
    if (mz->len < sizeof(*s) || __atomic_load_n(&s->magic,__ATOMIC_ACQUIRE)!=N2_MAGIC || s->version!=N2_VERSION) return -EPROTO;
    unsigned side = server ? 0 : 1;
    uint64_t owner = ((now_ms() & 0x7fffffff) << 32) | (uint32_t)getpid();
    /* Both roles serialize claims/reset; a dead initializer can be replaced.
     * ready is published only after the listening socket exists. */
    uint64_t lock = __atomic_load_n(&s->startup_lock, __ATOMIC_ACQUIRE);
    if (alive(lock) || !__atomic_compare_exchange_n(&s->startup_lock,&lock,owner,0,__ATOMIC_ACQ_REL,__ATOMIC_ACQUIRE)) return -EBUSY;
    int claim_error = 0;
    if (server) {
        if (alive(__atomic_load_n(&s->owner[0],__ATOMIC_ACQUIRE)) || alive(__atomic_load_n(&s->owner[1],__ATOMIC_ACQUIRE))) claim_error = EBUSY;
        else {
            __atomic_store_n(&s->ready,0,__ATOMIC_RELEASE);
            __atomic_store_n(&s->owner[0],owner,__ATOMIC_RELEASE);
            __atomic_store_n(&s->owner[1],0,__ATOMIC_RELEASE);
            __atomic_add_fetch(&s->epoch,1,__ATOMIC_RELEASE);
        }
    } else {
        if (!__atomic_load_n(&s->ready,__ATOMIC_ACQUIRE) || !alive(__atomic_load_n(&s->owner[0],__ATOMIC_ACQUIRE))) claim_error = ECONNREFUSED;
        else if (__atomic_load_n(&s->owner[1],__ATOMIC_ACQUIRE)) claim_error = EBUSY;
        else __atomic_store_n(&s->owner[1],owner,__ATOMIC_RELEASE);
    }
    __atomic_store_n(&s->startup_lock,0,__ATOMIC_RELEASE);
    if (claim_error) return -claim_error;
    struct n2_endpoint *ep = calloc(1,sizeof(*ep));
    if (!ep) { __atomic_store_n(&s->owner[side],owner|N2_CLOSED,__ATOMIC_RELEASE); return -ENOMEM; }
    ep->shared=s; ep->side=side; ep->owner=owner; ep->epoch=__atomic_load_n(&s->epoch,__ATOMIC_ACQUIRE);
    ep->port=port; ep->dscp=dscp; ep->nlocal=nlocal; ep->npeer=npeer;
    memcpy(ep->local,local,nlocal*4); memcpy(ep->peer,peer,npeer*4);
    ep->last_tick=now_ms(); endpoint=ep;
    int rc=xio_sctp_open(peer_service, local, nlocal, peer, npeer, port, &ep->xio);
    if (rc<0) { n2_close(ep); return rc; }
    usrsctp_init_nothreads(0,NULL,NULL);
    usrsctp_sysctl_set_sctp_ecn_enable(0);
    usrsctp_sysctl_set_sctp_no_csum_on_loopback(0);
    for (unsigned i=0; i<nlocal; i++) if (l25_sctp_register_ipv4(local[i])) { n2_close(ep); return -EADDRNOTAVAIL; }
    if (server) {
        ep->listener=new_socket(ep);
        if (!ep->listener || usrsctp_listen(ep->listener,16)) { int e=errno; n2_close(ep); return -e; }
    }
    if (server) __atomic_store_n(&s->ready,1,__ATOMIC_RELEASE);
    *out=ep; return 0;
}
int n2_poll(struct n2_endpoint *ep) {
    if (ep->closed) return -EBADF;
    if (__atomic_load_n(&ep->shared->epoch,__ATOMIC_ACQUIRE)!=ep->epoch) return -ESTALE;
    uint64_t peer=__atomic_load_n(&ep->shared->owner[1-ep->side],__ATOMIC_ACQUIRE);
    if ((peer & N2_CLOSED) || (ep->peer_owner && peer!=ep->peer_owner)) return -ECONNRESET;
    if (peer) ep->peer_owner=peer;
    uint64_t now=now_ms();
    if (now-ep->last_liveness>=500) {
        ep->last_liveness=now;
        if (peer && !alive(peer)) return -ECONNRESET;
    }
    unsigned count=0;
    uint8_t p[N2_MTU];
    while (count<64) {
        int rc=xio_sctp_receive(ep->xio,p,sizeof(p));
        if (rc==-EAGAIN) break;
        if (rc<0) return rc;
        count++;
        size_t length=(size_t)rc;
        if (length<36 || length>sizeof(p)) continue;
        uint32_t src,dst;
        memcpy(&src,p+12,4); memcpy(&dst,p+16,4);
        if (p[0]!=0x45 || p[9]!=132 ||
            ((unsigned)p[2]<<8 | p[3])!=length || checksum(p)!=0 ||
            (p[6]&0x3f) || p[7] || !contains(ep->local,ep->nlocal,dst) || !contains(ep->peer,ep->npeer,src)) continue;
        l25_sctp_input(p,length);
    }
    if (now>ep->last_tick) {
        uint64_t elapsed=now-ep->last_tick;
        usrsctp_handle_timers(elapsed>UINT32_MAX?UINT32_MAX:(uint32_t)elapsed);
        ep->last_tick=now;
    }
    l25_sctp_iterator_poll();
    return (int)count;
}
struct socket *n2_accept(struct n2_endpoint *ep, int *error) {
    struct socket *s=usrsctp_accept(ep->listener,NULL,NULL);
    *error=s?0:errno; return s;
}
struct socket *n2_connect(struct n2_endpoint *ep, int *error) {
    struct socket *s=new_socket(ep);
    if (!s) { *error=errno; return NULL; }
    struct sockaddr_in addresses[4]={0};
    for (unsigned i=0; i<ep->npeer; i++) {
        addresses[i].sin_family=AF_INET; addresses[i].sin_addr.s_addr=ep->peer[i]; addresses[i].sin_port=htons(ep->port);
    }
    if (usrsctp_connectx(s,(struct sockaddr *)addresses,ep->npeer,NULL) && errno!=EINPROGRESS) {
        *error=errno; usrsctp_close(s); return NULL;
    }
    ep->dial=s; *error=0; return s;
}
int n2_established(struct socket *s) {
    struct sctp_status status={0}; socklen_t len=sizeof(status);
    if (usrsctp_getsockopt(s,IPPROTO_SCTP,SCTP_STATUS,&status,&len)) return -errno;
    if (status.sstat_state!=SCTP_ESTABLISHED) return 0;
    if (status.sstat_outstrms<2 || status.sstat_instrms<2) return -EPROTO;
    return 1;
}
int n2_send(struct socket *s,const void *data,size_t size,unsigned stream) {
    if (!size || size>N2_MAX_PDU || stream>1) return -EMSGSIZE;
    struct sctp_sndinfo info={0}; info.snd_sid=stream; info.snd_ppid=htonl(60);
    ssize_t n=usrsctp_sendv(s,data,size,NULL,0,&info,sizeof(info),SCTP_SENDV_SNDINFO,0);
    return n<0?-errno:(int)n;
}
int n2_recv(struct socket *s,void *data,size_t size,unsigned *stream) {
    for (unsigned i=0;i<16;i++) {
        struct sctp_rcvinfo info={0}; socklen_t len=sizeof(info); unsigned type=0; int flags=0;
        ssize_t n=usrsctp_recvv(s,data,size,NULL,NULL,&info,&len,&type,&flags);
        if (n<=0) return n<0?-errno:0;
        if (flags & MSG_NOTIFICATION) {
            union sctp_notification *event=data;
            if ((size_t)n<sizeof(event->sn_header)) return -EPROTO;
            if (event->sn_header.sn_type==SCTP_SHUTDOWN_EVENT) return 0;
            if (event->sn_header.sn_type==SCTP_ASSOC_CHANGE) {
                if ((size_t)n<sizeof(event->sn_assoc_change)) return -EPROTO;
                unsigned state=event->sn_assoc_change.sac_state;
                if (state==SCTP_COMM_LOST || state==SCTP_CANT_STR_ASSOC || state==SCTP_RESTART) return -ECONNRESET;
                if (state==SCTP_SHUTDOWN_COMP) return 0;
            }
            continue;
        }
        if (!(flags&MSG_EOR)) return -EMSGSIZE;
        if (type!=SCTP_RECVV_RCVINFO || ntohl(info.rcv_ppid)!=60 || info.rcv_sid>1 || (info.rcv_flags&SCTP_UNORDERED)) return -EPROTO;
        *stream=info.rcv_sid; return (int)n;
    }
    return -EAGAIN;
}
void n2_socket_close(struct socket *s) { usrsctp_close(s); }
void n2_socket_abort(struct socket *s) {
    /* Endpoint loss cannot silently retain an association. Abort pending data
     * explicitly; no transparent replay into a replacement association. */
    struct linger linger={.l_onoff=1,.l_linger=0};
    usrsctp_setsockopt(s,SOL_SOCKET,SO_LINGER,&linger,sizeof(linger));
    usrsctp_close(s);
}
void n2_close(struct n2_endpoint *ep) {
    if (!ep || ep->closed) return;
    if (ep->listener) { usrsctp_close(ep->listener); ep->listener=NULL; }
    ep->closed=1;
    if (ep->xio) { xio_sctp_close(ep->xio); ep->xio=NULL; }
    __atomic_store_n(&ep->shared->owner[ep->side],ep->owner|N2_CLOSED,__ATOMIC_RELEASE);
    /* Keep tiny local handle and primary-owned shared objects alive. This
     * process-lifetime stack cannot reopen after Close; restart both peers. */
}
