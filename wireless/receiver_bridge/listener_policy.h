/* Preserve the fixed AirPlay endpoint across an abrupt SI child exit, and
 * enlarge the TCP receive buffer on CarPlay video listeners (6030 main 110,
 * 6031 altscreen 111) before listen()/accept() so SYN-ACK negotiates TCP
 * window scaling for high-BDP 2.4 GHz wireless links.
 * SO_REUSEADDR permits TIME_WAIT reuse on port 5000 only; never enable
 * SO_REUSEPORT or bypass the existing exclusive DIO owner lock. */
#ifndef MHI2Q_LISTENER_POLICY_H
#define MHI2Q_LISTENER_POLICY_H
#include <sys/socket.h>
#include <netinet/in.h>
#include <stddef.h>
#include <stdint.h>
static inline int mhi2q_prepare_airplay_listener(int fd,const struct sockaddr *address,
                                                socklen_t length,int enabled) {
    int type=0,one=1; socklen_t size=sizeof(type);
    uint16_t port=0;
    if(!enabled||!address||length<sizeof(struct sockaddr))return 0;
    if(address->sa_family==AF_INET) {
        if(length<sizeof(struct sockaddr_in))return 0;
        port=ntohs(((const struct sockaddr_in *)address)->sin_port);
    } else if(address->sa_family==AF_INET6) {
        if(length<sizeof(struct sockaddr_in6))return 0;
        port=ntohs(((const struct sockaddr_in6 *)address)->sin6_port);
    } else return 0;
    if(getsockopt(fd,SOL_SOCKET,SO_TYPE,&type,&size)||type!=SOCK_STREAM)return 0;
    if(port==5000u)
        return setsockopt(fd,SOL_SOCKET,SO_REUSEADDR,&one,sizeof(one));
    if(port==6030u||port==6031u) {
        int rcv=524288;
        if(setsockopt(fd,SOL_SOCKET,SO_RCVBUF,&rcv,sizeof(rcv))!=0) {
            rcv=262144;
            (void)setsockopt(fd,SOL_SOCKET,SO_RCVBUF,&rcv,sizeof(rcv));
        }
    }
    return 0;
}
#endif
