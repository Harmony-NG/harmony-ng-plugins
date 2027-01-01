/* Native JMGO N3 Ultimate control. Protocol derived from the supplied
 * JMGON3Ult-MQTT-Remote src/main.cpp (see LICENSE and README).
 * Native poll loop plus isolated Android TV TLS worker. No MQTT, ADB or firmware edits. */
#define _GNU_SOURCE
#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <time.h>
#include <unistd.h>
#include "plugin.h"
#include "remote_worker.h"
#include <sys/wait.h>

#define ID "jmgo-n3-ultimate"
#ifndef BT_SOCKET
#define BT_SOCKET "/tmp/hub_btstack.sock"
#endif
#ifndef WAKE_MS
#define WAKE_MS 8000
#endif
#ifndef ADV_MS
#define ADV_MS 250
#endif
#ifndef GAP_MS
#define GAP_MS 30
#endif
#ifndef BOOT_TIMEOUT_MS
#define BOOT_TIMEOUT_MS 60000
#endif
#ifndef BOOT_MIN_MS
#define BOOT_MIN_MS 15000
#endif
#define PROBE_INTERVAL_MS 1000
#define PROBE_CONNECT_MS 1000
#define PROBE_SUCCESSES 2
#define RECENT_OFF_MS 30000
#define SHUTDOWN_GRACE_MS 15000
#define HOME_HOLD_MS 100
#define HOME_CLOSE_MS 1000
#define OFF_HISTORY_MAX 8
#ifndef TCP_MS
#define TCP_MS 3000
#endif
#ifndef HOLD_MS
#define HOLD_MS 120
#endif
#define NAV_MAX 4
#define MSG_MAX 4096
typedef enum { NONE, WAKE, ON, OFF, HDMI, MENU, UP, DOWN, RIGHT, OK, LEFT, BACK, HOME } Command;
typedef struct {
    char id[32], device[64], host[64];
    struct sockaddr_in address;
    uint8_t mac[6];
    unsigned boot_timeout_ms, boot_min_ms;
    bool repeat;
    Command cmd;
    uint64_t queued;
} Job;
typedef struct { uint8_t key; unsigned after; } Tap;
static const Tap hdmi[] = {{0x16,300},{0x16,300},{0x16,300},{0x16,2300},
    {0x17,2000},{0x14,300},{0x17,2000},{0x14,300},{0x17,0}};
static const Tap off[] = {{0xdb,250},{0x14,250},{0x17,0}};
typedef enum { IDLE, WAIT_SHUTDOWN, PRE_ON, PRE_OFF, ADV, BOOT, PRESS, HOLD, RELEASE, AFTER } Phase;
static struct {
    Phase phase;
    Job job, pending, pending_wake, deferred_hdmi;
    bool cancel, pending_off, wake_queued, pressed, explicit_hdmi;
    const Tap *steps;
    Tap single;
    unsigned count, step, adv_index, adv_ok, ready_count, release_retries;
    uint64_t due, wake_start, net_deadline, boot_start, boot_deadline;
    int net, home_net;
    uint8_t packet[10];
    size_t packet_len, sent;
    bool connecting;
} s = {.net=-1,.home_net=-1};
static Job nav[NAV_MAX];
/* A reachable listener can outlive a shutdown. Track submitted final power
 * keys per projector, not a global guessed power state. */
static struct { Job target; uint64_t sent_at; bool valid; } recent_off[OFF_HISTORY_MAX];
static unsigned nav_count;
static volatile sig_atomic_t running = 1;
static int ipc = -1;

static uint64_t now_ms(void) {
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC,&t);
    return (uint64_t)t.tv_sec*1000+(uint64_t)t.tv_nsec/1000000;
}
static void on_signal(int sig) { (void)sig; running=0; }
static const char *names[]={"None","Wake","PowerOn","PowerOff","LegacyInputHdmi1","PowerMenu","Up","Down","Right","OK","Left","Back","Home"};
static int unix_send(const char *path, const char *msg) {
    if (!path || !*path || strlen(path)>=sizeof(((struct sockaddr_un *)0)->sun_path)) return -1;
    struct sockaddr_un a={.sun_family=AF_UNIX};
    strcpy(a.sun_path,path);
    return sendto(ipc,msg,strlen(msg),MSG_DONTWAIT,(struct sockaddr*)&a,sizeof(a))==(ssize_t)strlen(msg)?0:-1;
}
static void reply(const Job *j, bool ok, const char *reason) {
    printf("[%s] %s device=%s: %s\n",ok?"+":"-",names[j->cmd],j->device,reason);
    if (ok || !j->id[0]) return;
    plg_msg_t m={0};
    snprintf(m.id,sizeof(m.id),"%s",j->id);
    if(plg_reply(ipc,&m,0,reason)!=0) fprintf(stderr,"reply delivery failed\n");
}
/* The Hub produces compact JSON with unique keys and one config object.
 * Oversize strings must not silently become valid truncated values. */
static bool value(const char *buf,const char *key,char *out,size_t size) {
    char v[MSG_MAX+1];
    plg_json_str(buf,key,v,sizeof(v));
    if(strlen(v)>=size)return false;
    memcpy(out,v,strlen(v)+1);
    return true;
}
static bool present(const char *buf,const char *key) {
    char k[80];snprintf(k,sizeof(k),"\"%s\":",key);
    return strstr(buf,k)!=NULL;
}
static int nibble(char c) {
    if(c>='0'&&c<='9') return c-'0';
    if(c>='a'&&c<='f') return c-'a'+10;
    if(c>='A'&&c<='F') return c-'A'+10;
    return -1;
}
static bool mac_parse(const char *v,uint8_t out[6]) {
    if (!v || strlen(v)!=17) return false;
    unsigned any=0, all=255;
    for(unsigned i=0;i<6;i++){
        int a=nibble(v[i*3]),b=nibble(v[i*3+1]);
        if(a<0||b<0||(i<5&&v[i*3+2]!=':')) return false;
        out[i]=(uint8_t)(a*16+b); any|=out[i]; all&=out[i];
    }
    return any!=0 && all!=255;
}
static bool uint_field(const char *o,const char *key,unsigned lo,unsigned hi,unsigned def,unsigned *out) {
    char v[32];
    if(!present(o,key)){*out=def;return true;}
    if(!value(o,key,v,sizeof(v))||!v[0])return false;
    unsigned n=0;
    for(const char *p=v;*p;p++){if(*p<'0'||*p>'9'||n>hi/10)return false;n=n*10+(unsigned)(*p-'0');if(n>hi)return false;}
    if(n<lo)return false;
    *out=n;return true;
}
static bool config(const char *o,Job *j) {
    unsigned port=9005;char host[254],mac[32],ip_text[16];
    if(!value(o,"host",host,sizeof(host))||(!host[0]&&!value(o,"ip_address",host,sizeof(host)))||
       !host[0]||!value(o,"mac",mac,sizeof(mac))||!mac_parse(mac,j->mac)||
       !uint_field(o,"boot_timeout_ms",2000,180000,BOOT_TIMEOUT_MS,&j->boot_timeout_ms)||
       !uint_field(o,"boot_min_ms",0,180000,BOOT_MIN_MS,&j->boot_min_ms)||
       j->boot_min_ms>j->boot_timeout_ms)return false;
#ifdef JMGO_TEST_PORT_OVERRIDE
    /* The loopback harness needs an ephemeral listener. Never enabled in a release build. */
    if(!uint_field(o,"port",1,65535,9005,&port))return false;
#endif
    if(inet_pton(AF_INET,host,&j->address.sin_addr)!=1){
        /* Shared resolver bounds DNS failures; only hostname lookup may wait up to 1 s. */
        if(plg_lookup(host,ip_text,1000)!=0||inet_pton(AF_INET,ip_text,&j->address.sin_addr)!=1)return false;
    }
    uint32_t ip=ntohl(j->address.sin_addr.s_addr);
    if(ip==0||ip==UINT32_MAX||(ip>>28)>=14)return false;
    if(strlen(host)<sizeof(j->host))memcpy(j->host,host,strlen(host)+1);
    j->address.sin_family=AF_INET;j->address.sin_port=htons((uint16_t)port);
    /* Legacy auto_hdmi1 is deliberately ignored. */
    return true;
}
static Command command(const char *v) {
    if(!v)return NONE;
    for(unsigned i=1;i<sizeof(names)/sizeof(*names);i++)if(!strcasecmp(v,names[i]))return (Command)i;
    if(!strcasecmp(v,"LegacyHDMI1"))return HDMI;
    if(!strcasecmp(v,"Enter")||!strcasecmp(v,"Select"))return OK;
    return NONE;
}
static bool is_nav(Command c) { return c==UP||c==DOWN||c==RIGHT||c==LEFT||c==BACK||c==HOME||c==OK; }
static bool same_target(const Job *a,const Job *b) {
    return !strcmp(a->device,b->device)&&a->address.sin_addr.s_addr==b->address.sin_addr.s_addr&&
        a->address.sin_port==b->address.sin_port&&!memcmp(a->mac,b->mac,6);
}
static uint64_t off_until(const Job *j,unsigned duration) {
    uint64_t now=now_ms();
    for(unsigned i=0;i<OFF_HISTORY_MAX;i++)
        if(recent_off[i].valid&&now-recent_off[i].sent_at<duration&&same_target(j,&recent_off[i].target))
            return recent_off[i].sent_at+duration;
    return 0;
}
static bool recently_off(const Job *j) {return off_until(j,RECENT_OFF_MS)!=0;}
static bool waking(Command c) {return c==ON||c==WAKE;}
static void record_off(const Job *j) {
    unsigned slot=0;
    for(unsigned i=0;i<OFF_HISTORY_MAX;i++){
        if(recent_off[i].valid&&same_target(j,&recent_off[i].target)){slot=i;break;}
        if(!recent_off[i].valid||(recent_off[slot].valid&&recent_off[i].sent_at<recent_off[slot].sent_at))slot=i;
    }
    recent_off[slot].target=*j;recent_off[slot].sent_at=now_ms();recent_off[slot].valid=true;
}
static bool fd_nonblock(int fd);
/* One isolated TLS worker and a bounded command queue. Parent never waits for TLS. */
typedef struct { RemoteRequest req; Job job; bool pairing,automatic; } RemoteJob;
#define RQ_MAX 4
static RemoteJob rq[RQ_MAX], remote_active;
static unsigned rq_count;
static bool remote_busy;
static bool remote_initializing __attribute__((unused));
static bool remote_identity_unsaved, remote_cancel_after_reply;
static uint64_t remote_retry_at __attribute__((unused));
static int remote_fd=-1;
static pid_t remote_pid __attribute__((unused))=-1;
static uint64_t remote_deadline __attribute__((unused));
static bool remote_host(char *out,const char *in) {
    size_t n=strlen(in);if(!n||n>=64||in[0]=='.'||in[0]=='-')return false;
    for(size_t i=0;i<n;i++){
        unsigned char c=(unsigned char)in[i];
        if(!((c>='a'&&c<='z')||(c>='A'&&c<='Z')||(c>='0'&&c<='9')||c=='.'||c=='-'))return false;
        out[i]=(char)(c>='A'&&c<='Z'?c+32:c);
    }
    out[n]=0;return true;
}
static RemoteKind remote_command(const char *v) {
    if(!strcasecmp(v,"InputHdmi1")||!strcasecmp(v,"HDMI1")||!strcasecmp(v,"HDMI 1"))return R_HDMI1;
    if(!strcasecmp(v,"InputHdmi2")||!strcasecmp(v,"HDMI2")||!strcasecmp(v,"HDMI 2"))return R_HDMI2;
    if(!strcasecmp(v,"Connect"))return R_CONNECT;
    return R_NONE;
}
static void remote_result(const RemoteJob *r,bool ok,const char *why) {
    printf("[%s] remote kind=%d device=%s: %s\n",ok?"+":"-",r->req.kind,r->job.device,why);
    if(!ok&&!r->pairing&&!r->automatic&&r->job.id[0]){
        plg_msg_t m={0};snprintf(m.id,sizeof(m.id),"%s",r->job.id);
        plg_reply(ipc,&m,0,why);
    }
}
static void pair_error(const RemoteRequest *r,const char *why) {
    jmgo_pair_status(r->kind==R_PAIR_PIN?"pin":"start","error",why,0,0,r->host);
}
static bool queue_remote(RemoteJob r) {
    r.job.queued=now_ms();
    if(rq_count==RQ_MAX){if(r.pairing)pair_error(&r.req,"Remote queue full");else remote_result(&r,false,"remote queue full");return false;}
    rq[rq_count++]=r;return true;
}
static void remote_enqueue(const Job *j,RemoteKind kind,bool automatic) {
    RemoteJob r={.req={.kind=kind},.job=*j,.automatic=automatic};
    if(!remote_host(r.req.host,j->host)){remote_result(&r,false,"invalid remote hostname");return;}
    if(!automatic&&(kind==R_HDMI1||kind==R_HDMI2)){
        /* Latest explicit input wins while waiting for startup. Keep commands to other hosts. */
        for(unsigned i=0;i<rq_count;i++)if(!rq[i].pairing&&same_target(j,&rq[i].job)&&
            (rq[i].req.kind==R_HDMI1||rq[i].req.kind==R_HDMI2)){r.job.queued=now_ms();rq[i]=r;return;}
    }
    if(automatic&&(rq_count||remote_busy))return;
    queue_remote(r);
}
static void remote_stop(const char *why) {
    if(remote_busy){
        if(remote_active.pairing)pair_error(&remote_active.req,why);
        else remote_result(&remote_active,false,why);
    }
    remote_busy=false;remote_initializing=false;remote_identity_unsaved=false;remote_cancel_after_reply=false;
#ifndef JMGO_TEST_REMOTE
    if(remote_fd>=0)close(remote_fd);
    if(remote_pid>0){kill(remote_pid,SIGKILL);pid_t r=waitpid(remote_pid,NULL,WNOHANG);if(r==remote_pid||(r<0&&errno==ECHILD))remote_pid=-1;}
#endif
    remote_fd=-1;
    /* Keep pid until waitpid has reaped it; never spawn unbounded children. */
}
static void remote_cancel_host(const Job *j,const char *why) {
    char h[64];if(!remote_host(h,j->host))return;
    for(unsigned i=0;i<rq_count;){
        if(!strcmp(rq[i].req.host,h)){
            if(rq[i].pairing)pair_error(&rq[i].req,why);else remote_result(&rq[i],false,why);
            memmove(rq+i,rq+i+1,(--rq_count-i)*sizeof(*rq));
        }else i++;
    }
    /* Close the authenticated session when shutting down even if it is idle.
       A request for another host is left alone. */
    if(!remote_initializing&&!strcmp(remote_active.req.host,h)){
        /* Preserve an unsaved key across PowerOff. If pairing is in flight,
           cancel it after the worker reports whether persistence succeeded. */
        if(remote_identity_unsaved){
            if(remote_busy)remote_cancel_after_reply=true;
        }else remote_stop(why);
    }
}
static void remote_pump(void) {
#ifndef JMGO_TEST_REMOTE
    pid_t reaped=remote_pid>0?waitpid(remote_pid,NULL,WNOHANG):0;
    if(reaped>0||(reaped<0&&errno==ECHILD)){
        if(remote_fd>=0)close(remote_fd);
        remote_fd=-1;remote_pid=-1;
        if(remote_busy){
            if(remote_active.pairing)pair_error(&remote_active.req,"Remote worker exited");
            else remote_result(&remote_active,false,"remote worker exited");
        }
        if(remote_initializing){remote_retry_at=now_ms()+5000;fprintf(stderr,"remote identity worker exited during initialization\n");}
        remote_busy=false;remote_initializing=false;remote_identity_unsaved=false;remote_cancel_after_reply=false;
    }
    if(remote_initializing){
        RemoteResult result;ssize_t n=recv(remote_fd,&result,sizeof(result),MSG_DONTWAIT);
        if(n==(ssize_t)sizeof(result)&&(result.status==REMOTE_OK||result.status==REMOTE_IDENTITY_UNSAVED)){
            remote_initializing=false;
            remote_identity_unsaved=result.status==REMOTE_IDENTITY_UNSAVED;
            puts(remote_identity_unsaved?"[!] remote identity ready in memory; storage unavailable":"[+] remote identity ready");
        }else if(n>=0||(errno!=EAGAIN&&errno!=EWOULDBLOCK&&errno!=EINTR)){
            fprintf(stderr,"remote identity initialization failed\n");
            remote_stop("remote identity initialization failed");remote_retry_at=now_ms()+5000;
        }
        /* Key generation may take minutes on the Hub. No command deadline applies
           to it, and PowerOff must never kill this worker while it is preparing. */
        if(remote_initializing){
            if(rq_count&&!rq[0].pairing&&now_ms()-rq[0].job.queued>185000){
                remote_result(&rq[0],false,"remote command expired while initializing identity");
                memmove(rq,rq+1,(--rq_count)*sizeof(*rq));
            }
            return;
        }
    }
    if(remote_busy){
        RemoteResult result;ssize_t n=recv(remote_fd,&result,sizeof(result),MSG_DONTWAIT);
        if(n==(ssize_t)sizeof(result)){
            remote_identity_unsaved=result.status==REMOTE_IDENTITY_UNSAVED;
            if(remote_cancel_after_reply){
                remote_cancel_after_reply=false;
                if(!remote_identity_unsaved){remote_stop("power-off in progress");return;}
            }
            if(!remote_active.pairing){
                const char *why;
                switch(result.status){
                    case REMOTE_OK:why="TLS command submitted (input not verified)";break;
                    case REMOTE_NOT_PAIRED:why="Projector not paired; pair with JMGO first";break;
                    case REMOTE_KEY_CHANGED:why="Projector key changed; pair again";break;
                    case REMOTE_WRITE_FAILED:why="TLS write failed; delivery uncertain";break;
                    case REMOTE_IDENTITY_FAILED:why="Remote identity unavailable";break;
                    case REMOTE_IDENTITY_UNSAVED:why="Client identity not saved; free Hub storage and retry pairing";break;
                    default:why="Remote connection unavailable or timed out";break;
                }
                remote_result(&remote_active,result.status==REMOTE_OK,why);
            }
            remote_busy=false;
        }else if(now_ms()>=remote_deadline||(n<0&&errno!=EAGAIN&&errno!=EWOULDBLOCK&&errno!=EINTR)||n==0){
            remote_stop("remote worker timeout or disconnect");
        }
    }
    /* Prepare the identity at plugin startup, even if no TLS request exists.
       Reap a dead child before starting a replacement. */
    if(remote_fd<0){
        if(remote_pid>0||now_ms()<remote_retry_at)return;
        int pair[2];
        if(socketpair(AF_UNIX,SOCK_SEQPACKET,0,pair))goto spawn_fail;
        pid_t owner=getpid();pid_t pid=fork();
        if(pid==0){close(pair[0]);jmgo_remote_worker(pair[1],ipc,s.net>=0?s.net:s.home_net,owner);_exit(1);}
        close(pair[1]);
        if(pid<0){close(pair[0]);goto spawn_fail;}
        remote_pid=pid;remote_fd=pair[0];
        if(!fd_nonblock(remote_fd)){remote_stop("cannot configure remote worker");goto spawn_fail;}
        remote_initializing=true;return;
    }
    if(remote_busy||!rq_count)return;
    if(!rq[0].pairing&&(s.phase!=IDLE||s.pending_off))return;
    if(!rq[0].pairing&&now_ms()-rq[0].job.queued>185000){remote_result(&rq[0],false,"remote command expired");memmove(rq,rq+1,(--rq_count)*sizeof(*rq));return;}
    remote_active=rq[0];memmove(rq,rq+1,(--rq_count)*sizeof(*rq));
    remote_active.req.deadline=now_ms()+25000;
    remote_deadline=now_ms()+30000;
    if(send(remote_fd,&remote_active.req,sizeof(remote_active.req),MSG_DONTWAIT|MSG_NOSIGNAL)!=(ssize_t)sizeof(remote_active.req)){
        remote_busy=true;remote_stop("remote worker queue unavailable");return;
    }
    remote_busy=true;return;
spawn_fail:
    remote_retry_at=now_ms()+5000;
    fprintf(stderr,"cannot start remote worker\n");
    if(rq_count){
        if(rq[0].pairing)pair_error(&rq[0].req,"Cannot start remote worker");else remote_result(&rq[0],false,"cannot start remote worker");
        memmove(rq,rq+1,(--rq_count)*sizeof(*rq));
    }
#endif
}
static bool remote_pair(const char *buf,const char *action) {
    bool pin=!strcmp(action,"finish_pair");if(!pin&&strcmp(action,"start_pair"))return false;
    RemoteJob r={.req={.kind=pin?R_PAIR_PIN:R_PAIR_START},.pairing=true};
    char host[254],token[32];
    if(!value(buf,"host",host,sizeof(host))||!remote_host(r.req.host,host)||
        (pin&&(!value(buf,"pin",token,sizeof(token))||strlen(token)!=6))){
        pair_error(&r.req,"Invalid pairing host or PIN");return true;
    }
    if(pin){for(unsigned i=0;i<6;i++)if(nibble(token[i])<0){pair_error(&r.req,"PIN must be hexadecimal");return true;}memcpy(r.req.pin,token,7);}
#ifndef JMGO_TEST_REMOTE
    /* The Hub's pairing HTTP request has a much shorter timeout than RSA
       generation. Do not leave an abandoned pairing queued for minutes. */
    if(remote_initializing||remote_fd<0){pair_error(&r.req,"Remote identity is initializing; wait for client key saved in plugin log");return true;}
#endif
    /* The worker publishes pairing status before returning its IPC result.
       Queue a matching next pairing step if it arrives in that interval. */
    if(remote_busy&&remote_active.req.kind==(pin?R_PAIR_START:R_PAIR_PIN)&&
       !strcmp(remote_active.req.host,r.req.host)&&!rq_count){queue_remote(r);return true;}
    if(remote_busy||rq_count){pair_error(&r.req,"Remote worker busy; retry shortly");return true;}
    queue_remote(r);return true;
}
static bool wake_send(unsigned i,const uint8_t mac[6]) {
    /* BLE AD length includes type; 14 manufacturer bytes, no extra flags as in ESP source. */
    uint8_t b[16]={0x0f,0xff,0x46,0,(uint8_t)(i%5+1),0,0,0,0,0,0,255,255,255,255,255};
    for(unsigned k=0;k<6;k++)b[5+k]=mac[5-k];
    char cmd[80]="adv ";
    for(unsigned k=0;k<sizeof(b);k++)snprintf(cmd+4+2*k,3,"%02X",b[k]);
    snprintf(cmd+4+2*sizeof(b),sizeof(cmd)-4-2*sizeof(b)," %u\n",(unsigned)ADV_MS);
    return unix_send(BT_SOCKET,cmd)==0;
}
static void close_net(void) {if(s.net>=0)close(s.net);s.net=-1;}
static void close_home(void) {if(s.home_net>=0)close(s.home_net);s.home_net=-1;}
static void done(bool ok,const char *reason) {
    close_net();close_home();reply(&s.job,ok,reason);
    if(s.explicit_hdmi&&!ok)reply(&s.deferred_hdmi,false,reason);
    if(s.job.cmd==ON||s.job.cmd==WAKE){
        if(!ok)remote_cancel_host(&s.job,"wake failed");
        else if(!s.pending_off&&!s.cancel&&s.job.cmd==ON)remote_enqueue(&s.job,R_CONNECT,true);
    }
    s.explicit_hdmi=false;s.phase=IDLE;s.pressed=false;s.cancel=false;
}
static void start(const Job *j);
static void start_steps(const Tap *steps,unsigned count) {
    s.steps=steps;s.count=count;s.step=0;s.sent=0;s.release_retries=0;s.phase=PRESS;s.due=now_ms();
}
static void start(const Job *j) {
    s.job=*j;s.cancel=false;s.pressed=false;s.sent=0;s.explicit_hdmi=false;
    printf("[*] %s device=%s started\n",names[j->cmd],j->device);
    uint64_t grace=waking(j->cmd)?off_until(j,SHUTDOWN_GRACE_MS):0;
    if(grace){s.phase=WAIT_SHUTDOWN;s.due=grace;puts("[*] wake deferred until shutdown grace expires");return;}
    switch(j->cmd) {
        case ON:s.phase=PRE_ON;s.due=now_ms();break;
        case WAKE:s.phase=ADV;s.wake_start=s.due=now_ms();s.adv_index=s.adv_ok=0;break;
        case HDMI:start_steps(hdmi,sizeof(hdmi)/sizeof(*hdmi));break;
        case OFF:s.phase=PRE_OFF;s.due=now_ms();break;
        default:
            s.single=(Tap){j->cmd==MENU?0xdb:j->cmd==UP?0x13:j->cmd==DOWN?0x14:j->cmd==RIGHT?0x16:j->cmd==LEFT?0x15:j->cmd==BACK?0x04:j->cmd==HOME?0x03:0x17,
              j->cmd==MENU?0:j->cmd==HOME?HOME_CLOSE_MS:120};
            start_steps(&s.single,1);break;
    }
}
static void packet_build(uint8_t key,bool press) {
    const uint8_t p[]={8,0x12,6,0x0a,4,8,key,0x10,press?1:0};
    const uint8_t m[]={9,0x12,7,0x0a,5,8,0xdb,0x0f,0x10,press?1:0};
    s.packet_len=key==0xdb?sizeof(m):sizeof(p);
    memcpy(s.packet,key==0xdb?m:p,s.packet_len);s.sent=0;
}
static bool fd_nonblock(int fd) {int f=fcntl(fd,F_GETFL,0);return f>=0&&fcntl(fd,F_SETFL,f|O_NONBLOCK)==0;}
/* A probe is a TCP connect followed by close. It does not send an invented
   key or protocol packet. Two consecutive successes avoid a transient listener.
   This indicates transport availability, not Android UI readiness. */
static bool probing(void){return s.phase==BOOT||s.phase==PRE_ON||s.phase==PRE_OFF;}
static void begin_boot(void){
    s.phase=BOOT;s.due=s.boot_start=now_ms();s.boot_deadline=s.boot_start+s.job.boot_timeout_ms;
    s.ready_count=0;
}
static void probe_result(int err) {
    close_net();s.connecting=false;
    uint64_t now=now_ms();
    if(s.phase==PRE_ON){
        if(s.pending_off){done(true,"PowerOn superseded before wake");return;}
        if(!err&&!recently_off(&s.job)){if(s.explicit_hdmi&&!s.pending_off)start_steps(hdmi,sizeof(hdmi)/sizeof(*hdmi));else done(true,"TCP listener already reachable; wake skipped");return;}
        s.phase=ADV;s.wake_start=s.due=now;s.adv_index=s.adv_ok=0;
        return;
    }
    if(s.phase==PRE_OFF){
        if(!err)start_steps(off,sizeof(off)/sizeof(*off));
        else if(err==ECONNREFUSED||err==EHOSTUNREACH||err==ETIMEDOUT){
            char msg[160];snprintf(msg,sizeof(msg),"TCP listener unavailable (%s); projector state unknown, no power keys sent",strerror(err));done(true,msg);
        }
        else {char msg[128];snprintf(msg,sizeof(msg),"TCP power-off probe: %s",strerror(err));done(false,msg);}
        return;
    }
    if(now>=s.boot_deadline){
        if(s.pending_off){reply(&s.pending,false,"projector readiness timeout; power-off not sent");s.pending_off=false;}
        done(false,"projector readiness timeout; deferred command skipped");return;
    }
    if(!err){
        if(s.ready_count<PROBE_SUCCESSES)s.ready_count++;
        if(s.ready_count>=PROBE_SUCCESSES&&now-s.wake_start>=s.job.boot_min_ms){
            printf("[*] TCP reachable and minimum wake delay elapsed; UI state unknown\n");
            if(s.pending_off){
                Job j=s.pending;
                done(true,"wake complete; deferred PowerOff follows");s.pending_off=false;s.job=j;
                start_steps(off,sizeof(off)/sizeof(*off));
            }else if(s.explicit_hdmi)start_steps(hdmi,sizeof(hdmi)/sizeof(*hdmi));
            else done(true,"wake advertisements submitted; TCP reachable (UI state unknown)");
            return;
        }
    }else s.ready_count=0;
    s.due=now+PROBE_INTERVAL_MS;
    if(s.due>s.boot_deadline)s.due=s.boot_deadline;
}
static void probe_begin(void) {
    if(s.phase==BOOT&&now_ms()>=s.boot_deadline){probe_result(ETIMEDOUT);return;}
    s.net=socket(AF_INET,SOCK_STREAM,0);
    if(s.net<0||!fd_nonblock(s.net)){probe_result(errno?errno:EIO);return;}
    s.net_deadline=now_ms()+(s.phase==PRE_OFF?TCP_MS:PROBE_CONNECT_MS);
    if(s.phase==BOOT&&s.net_deadline>s.boot_deadline)s.net_deadline=s.boot_deadline;
    int r=connect(s.net,(struct sockaddr*)&s.job.address,sizeof(s.job.address));
    if(r==0){probe_result(0);return;}
    if(errno!=EINPROGRESS){probe_result(errno);return;}
    s.connecting=true;
}
static void network_fail(const char *why) {
    /* Never retry a press (the peer may already have seen it). Try one release if
       a complete or partial press was written; no repeat of a failed release. */
    bool release=s.phase==PRESS&&(s.sent>0||s.pressed);
    close_net();
    if(release){s.pressed=true;s.cancel=true;s.phase=RELEASE;s.due=now_ms();fprintf(stderr,"press uncertain: %s; attempting release\n",why);}
    else if(s.phase==RELEASE&&s.release_retries++<1){s.due=now_ms()+100;fprintf(stderr,"release failed: %s; retrying once\n",why);}
    else done(false,why);
}
static void network_errno(const char *what,int err){char msg[160];snprintf(msg,sizeof(msg),"%s: %s",what,strerror(err));network_fail(msg);}
static void net_begin(void) {
    packet_build(s.steps[s.step].key,s.phase==PRESS);
    if(s.phase==RELEASE&&s.home_net>=0){s.net=s.home_net;s.home_net=-1;s.connecting=false;s.net_deadline=now_ms()+TCP_MS;return;}
    s.net=socket(AF_INET,SOCK_STREAM,0);
    if(s.net<0||!fd_nonblock(s.net)){network_errno("TCP socket failed",errno);return;}
    s.net_deadline=now_ms()+TCP_MS;
    int r=connect(s.net,(struct sockaddr*)&s.job.address,sizeof(s.job.address));
    if(r<0&&errno!=EINPROGRESS){network_errno("TCP connect failed",errno);return;}
    s.connecting=r<0;
}
static void net_progress(void) {
    if(probing()){
        int err=0;socklen_t n=sizeof(err);
        if(now_ms()>=s.net_deadline)err=ETIMEDOUT;
        else if(getsockopt(s.net,SOL_SOCKET,SO_ERROR,&err,&n)!=0)err=errno;
        probe_result(err);return;
    }
    if(s.connecting){
        int err=0;socklen_t n=sizeof(err);
        if(getsockopt(s.net,SOL_SOCKET,SO_ERROR,&err,&n)<0)err=errno;
        if(err){network_errno("TCP connect failed",err);return;}
        s.connecting=false;
    }
    ssize_t n=send(s.net,s.packet+s.sent,s.packet_len-s.sent,MSG_NOSIGNAL);
    if(n<0&&(errno==EAGAIN||errno==EWOULDBLOCK||errno==EINTR))return;
    if(n<=0){network_errno("TCP write failed",n==0?EPIPE:errno);return;}
    s.sent+=(size_t)n;
    if(s.sent<s.packet_len)return;
    if(s.job.cmd==HOME){s.home_net=s.net;s.net=-1;}else close_net();
    if(s.phase==PRESS){
        if(s.job.cmd==OFF&&s.steps==off&&s.step+1==s.count)record_off(&s.job);
        s.pressed=true;s.phase=HOLD;s.due=now_ms()+(s.job.cmd==HOME?HOME_HOLD_MS:HOLD_MS);}
    else {
        if(s.job.cmd==OFF&&s.steps==off&&s.step+1==s.count)record_off(&s.job);
        s.pressed=false;
        if(s.cancel&&s.job.cmd!=HOME){done(false,"cancelled after key release");return;}
        s.phase=AFTER;s.due=now_ms()+s.steps[s.step].after;
    }
}
static void clear_nav(const char *why) {
    for(unsigned i=0;i<nav_count;i++)reply(&nav[i],false,why);
    nav_count=0;
}
static void advance(void) {
    uint64_t now=now_ms();
    if(s.net>=0){
        if(probing()){
            if(now>=s.net_deadline)probe_result(ETIMEDOUT);
            return;
        }
        if(s.cancel&&s.phase==PRESS&&s.sent==0){done(false,"cancelled before key press");return;}
        if(now>=s.net_deadline)network_fail("TCP timeout");
        return;
    }
    if(s.phase==IDLE){
        if(s.pending_off){Job j=s.pending;s.pending_off=false;start(&j);}
        else if(s.wake_queued){Job j=s.pending_wake;s.wake_queued=false;start(&j);}
        else if(nav_count){
            Job j=nav[0];memmove(nav,nav+1,(--nav_count)*sizeof(*nav));
            if(now-j.queued>1000)reply(&j,false,"navigation expired");else start(&j);
        }
        return;
    }
    if(s.cancel&&!s.pressed&&s.phase!=RELEASE&&s.home_net<0){done(false,"cancelled by PowerOff");return;}
    if(now<s.due)return;
    switch(s.phase){
        case WAIT_SHUTDOWN:
            /* The earlier final power-off key was sent, even if port 9005 still answers. */
            s.phase=ADV;s.wake_start=s.due=now;s.adv_index=s.adv_ok=0;break;
        case ADV:
            if(s.adv_index&&now-s.wake_start>=WAKE_MS){
                if(!s.adv_ok)done(false,"all hub_btstack datagrams failed");
                else if(s.job.cmd==ON||s.pending_off||s.explicit_hdmi)begin_boot();
                else done(true,"wake advertisements submitted (projector state unknown)");
            }else{
                if(wake_send(s.adv_index,s.job.mac))s.adv_ok++;
                else fprintf(stderr,"hub_btstack advertisement failed: %s\n",strerror(errno));
                s.adv_index++;s.due=now+ADV_MS+GAP_MS;
            }
            break;
        case PRE_ON:case PRE_OFF:case BOOT:probe_begin();break;
        case PRESS:case RELEASE:net_begin();break;
        case HOLD:s.phase=RELEASE;s.due=now;break;
        case AFTER:
            if(++s.step==s.count){
                done(!s.cancel,s.cancel?"cancelled after key release":"TCP packets written (projector state unknown)");
            }
            else{s.sent=0;s.release_retries=0;s.phase=PRESS;s.due=now;}
            break;
        default:break;
    }
}
static void dispatch(Job *j,bool repeat) {
    j->queued=now_ms();j->repeat=repeat;
    if(j->cmd==OFF&&s.wake_queued&&same_target(j,&s.pending_wake)){
        reply(&s.pending_wake,false,"deferred wake cancelled by PowerOff");s.wake_queued=false;
        remote_cancel_host(j,"cancelled by PowerOff");
    }
    if(s.phase==IDLE&&!s.pending_off&&!s.wake_queued&&!nav_count){
        if(j->cmd==OFF){
            remote_cancel_host(j,"cancelled by PowerOff");
            if(off_until(j,SHUTDOWN_GRACE_MS)){
                reply(j,true,"shutdown grace active; no additional power keys sent, projector state unknown");return;
            }
        }
        start(j);return;
    }
    if(same_target(j,&s.job)){
        if(waking(j->cmd)){
            if(s.pending_off||s.job.cmd==OFF){
                if(!s.wake_queued){s.pending_wake=*j;s.wake_queued=true;}
                else if(j->cmd==ON)s.pending_wake.cmd=ON;
                return;
            }
            if(waking(s.job.cmd)){
                /* A PowerOn following an explicit Wake also needs the readiness wait. */
                if(j->cmd==ON)s.job.cmd=ON;
                return;
            }
        }
        if(j->cmd==OFF&&s.phase==WAIT_SHUTDOWN){
            remote_cancel_host(j,"cancelled by PowerOff");
            done(false,"deferred wake cancelled by PowerOff");
            reply(j,true,"shutdown grace active; no additional power keys sent, projector state unknown");return;
        }
        if(!s.pending_off&&waking(s.job.cmd)&&j->cmd==HDMI){
            if(s.phase==WAIT_SHUTDOWN||s.phase==PRE_ON||s.phase==ADV||s.phase==BOOT){
                if(!s.explicit_hdmi){s.deferred_hdmi=*j;s.explicit_hdmi=true;}
                return;
            }
            if(s.steps==hdmi)return;
        }
        if(j->cmd==s.job.cmd&&(j->cmd==OFF||j->cmd==HDMI))return;
    }
    if(s.pending_off&&j->cmd==OFF&&same_target(j,&s.pending))return;
    if(j->cmd==OFF&&same_target(j,&s.job)&&s.job.cmd!=OFF&&!s.pending_off){
        remote_cancel_host(j,"cancelled by PowerOff");
        clear_nav("cancelled by PowerOff");s.pending=*j;s.pending_off=true;
        if(s.phase==ADV||s.phase==BOOT){
            if(s.explicit_hdmi){reply(&s.deferred_hdmi,false,"cancelled by PowerOff");s.explicit_hdmi=false;}
            return;}
        if(s.phase!=PRE_ON)s.cancel=true;
        return;
    }
    if(is_nav(j->cmd)&&is_nav(s.job.cmd)&&!s.pending_off&&same_target(j,&s.job)&&nav_count<NAV_MAX){
        nav[nav_count++]=*j;return;
    }
    if(!repeat)reply(j,false,"busy; wait for current command");
}
static void receive(void) {
    char buf[MSG_MAX+1];ssize_t n=recv(ipc,buf,MSG_MAX,MSG_DONTWAIT|MSG_TRUNC);
    if(n<=0||n>=MSG_MAX||memchr(buf,0,(size_t)n))return;
    buf[n]=0;
    if(buf[0]!='{'||buf[n-1]!='}'||strstr(buf,"\\u0000")||present(buf,"event"))return;
    Job j={0};char plugin[64],action[24],name[64],ts[32];
    if(!value(buf,"plugin_id",plugin,sizeof(plugin))||strcmp(plugin,ID)||
       !value(buf,"action",action,sizeof(action)))return;
    if(remote_pair(buf,action))return;
    if(!value(buf,"device_id",j.device,sizeof(j.device))||!j.device[0]||
       !value(buf,"id",j.id,sizeof(j.id))||!value(buf,"action",action,sizeof(action))||
       !value(buf,"command",name,sizeof(name)))return;
    const char *cfg=strstr(buf,"\"config\":");
    if(!cfg)return;
    cfg+=9;while(*cfg==' ')cfg++;
    if(*cfg!='{')return;
    j.cmd=command(name);
    RemoteKind rk=remote_command(name);
    if(!action[0])strcpy(action,"tap");
    bool repeat=!strcmp(action,"repeat");
    if(strcmp(action,"tap")&&strcmp(action,"press")&&strcmp(action,"release")&&!repeat){reply(&j,false,"unsupported action");return;}
    if(j.cmd==NONE&&rk==R_NONE){reply(&j,false,"unsupported command");return;}
    if(rk!=R_NONE){
        if(repeat||!strcmp(action,"release"))return;
        if(!config(cfg,&j)){remote_result(&(RemoteJob){.req={.kind=rk},.job=j},false,"invalid projector configuration");return;}
        if((s.pending_off||(s.phase!=IDLE&&s.job.cmd==OFF))&&
           !(s.wake_queued&&same_target(&j,&s.pending_wake)&&(rk==R_HDMI1||rk==R_HDMI2))){
            remote_result(&(RemoteJob){.req={.kind=rk},.job=j},false,"power-off in progress");return;
        }
        remote_enqueue(&j,rk,false);return;
    }
    if(repeat){
        if(!is_nav(j.cmd)||j.cmd==OK||j.cmd==HOME||j.cmd==BACK)return;
        if(value(buf,"ts",ts,sizeof(ts))&&ts[0]){
            uint64_t t=strtoull(ts,NULL,10),now=now_ms();
            if(t&&now>t&&now-t>1000)return;
        }
    }
    if(!config(cfg,&j)){reply(&j,false,"invalid host/MAC/boot timeout configuration");return;}
    if(!strcmp(action,"release")){
        for(unsigned i=0;i<nav_count;){
            if(nav[i].repeat&&nav[i].cmd==j.cmd&&same_target(&nav[i],&j))
                memmove(nav+i,nav+i+1,(--nav_count-i)*sizeof(*nav));
            else i++;
        }
        return;
    }
    dispatch(&j,repeat);
}
static int wait_ms(void) {
    if(s.phase==IDLE)return s.pending_off||s.wake_queued||nav_count?0:100;
    uint64_t now=now_ms(), due=s.net>=0?s.net_deadline:s.due;
    if(s.cancel&&!s.pressed&&s.net<0&&s.phase!=RELEASE&&s.home_net<0)return 0;
    return due<=now?0:due-now>100?100:(int)(due-now);
}
int main(int argc,char **argv) {
    const char *path=argc>1?argv[1]:getenv("HARMONY_SOCKET");
    if(!path||!*path)path="/tmp/plugins/" ID ".sock";
    if(strlen(path)>=sizeof(((struct sockaddr_un*)0)->sun_path))return 1;
    setvbuf(stdout,NULL,_IOLBF,0);
    struct sigaction sa={.sa_handler=on_signal};sigemptyset(&sa.sa_mask);
    sigaction(SIGTERM,&sa,NULL);sigaction(SIGINT,&sa,NULL);signal(SIGPIPE,SIG_IGN);
    ipc=socket(AF_UNIX,SOCK_DGRAM,0);
    if(ipc<0||!fd_nonblock(ipc))return 1;
    struct sockaddr_un a={.sun_family=AF_UNIX};strcpy(a.sun_path,path);
    unlink(path);umask(0077);
    if(bind(ipc,(struct sockaddr*)&a,sizeof(a))<0){perror("bind");close(ipc);return 1;}
    printf("[*] %s listening on %s\n",ID,path);
    while(running){
        advance();remote_pump();
        struct pollfd p[2]={{.fd=ipc,.events=POLLIN},{.fd=s.net,.events=POLLOUT}};
        int r=poll(p,2,wait_ms());
        if(r<0){if(errno==EINTR)continue;perror("poll");break;}
        if(!running)break;
        if(s.net>=0&&p[1].revents)net_progress();
        if(p[0].revents&POLLIN)receive();
        if(p[0].revents&(POLLERR|POLLHUP|POLLNVAL))break;
    }
    /* A short best-effort release on shutdown; never wait past the supervisor grace. */
    if(s.phase!=IDLE&&(s.pressed||(s.phase==PRESS&&s.sent))){
        close_net();s.phase=RELEASE;s.cancel=true;net_begin();
        if(s.net>=0){struct pollfd p={.fd=s.net,.events=POLLOUT};if(poll(&p,1,200)>0)net_progress();}
    }
    if(s.phase!=IDLE)done(false,"plugin stopping");
    if(s.pending_off)reply(&s.pending,false,"plugin stopping");
    if(s.wake_queued)reply(&s.pending_wake,false,"plugin stopping");
    clear_nav("plugin stopping");
    remote_stop("plugin stopping");
    close(ipc);unlink(path);return 0;
}
