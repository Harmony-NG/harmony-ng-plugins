/* Optional test transport for environments without named Unix sockets.
 * The daemon's real socketpair worker IPC and all network TCP calls remain
 * untouched. Only the hub-facing datagram socket is supplied by the test. */
#define _GNU_SOURCE
#include <errno.h>
#include <stdlib.h>
#include <sys/socket.h>
#include <unistd.h>

int __real_socket(int domain,int type,int protocol);
int __real_bind(int fd,const struct sockaddr *addr,socklen_t len);
ssize_t __real_sendto(int fd,const void *buf,size_t len,int flags,const struct sockaddr *addr,socklen_t addrlen);
static int test_ipc=-1;

int __wrap_socket(int domain,int type,int protocol) {
    const char *env=getenv("JMGO_TEST_IPC_FD");
    if(env&&test_ipc<0&&domain==AF_UNIX&&type==SOCK_DGRAM){
        test_ipc=atoi(env);
        return test_ipc;
    }
    return __real_socket(domain,type,protocol);
}
int __wrap_bind(int fd,const struct sockaddr *addr,socklen_t len) {
    if(fd==test_ipc&&addr->sa_family==AF_UNIX)return 0;
    return __real_bind(fd,addr,len);
}
ssize_t __wrap_sendto(int fd,const void *buf,size_t len,int flags,const struct sockaddr *addr,socklen_t addrlen) {
    if(fd==test_ipc)return send(fd,buf,len,flags);
    return __real_sendto(fd,buf,len,flags,addr,addrlen);
}
