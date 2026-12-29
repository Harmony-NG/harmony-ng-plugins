#ifndef JMGO_REMOTE_WORKER_H
#define JMGO_REMOTE_WORKER_H
#include <stdint.h>
#include <sys/types.h>
typedef enum { R_NONE,R_PAIR_START,R_PAIR_PIN,R_CONNECT,R_HDMI1,R_HDMI2,R_HOME,R_BACK,R_LEFT } RemoteKind;
typedef struct { RemoteKind kind; char host[64],pin[7]; uint64_t deadline; } RemoteRequest;
typedef struct { int ok; } RemoteResult;
void jmgo_remote_worker(int fd,int parent_ipc,int parent_net,pid_t owner);
void jmgo_pair_status(const char *action,const char *stage,const char *msg,int ok,int paired,const char *host);
const char *jmgo_hdmi_uri(unsigned input);
#endif
