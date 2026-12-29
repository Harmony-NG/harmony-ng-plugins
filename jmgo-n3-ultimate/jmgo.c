/* Native JMGO N3 Ultimate control. Protocol derived from the supplied
 * JMGON3Ult-MQTT-Remote src/main.cpp (see LICENSE and README).
 * One poll loop; every socket is nonblocking. No MQTT, HCI or firmware edits. */
#define _POSIX_C_SOURCE 200809L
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
#include "cJSON.h"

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
#define PROBE_INTERVAL_MS 1000
#define PROBE_CONNECT_MS 1000
#define PROBE_SUCCESSES 2
#ifndef TCP_MS
#define TCP_MS 3000
#endif
#ifndef HOLD_MS
#define HOLD_MS 120
#endif
#define NAV_MAX 4
#define MSG_MAX 4096
typedef enum { NONE, WAKE, ON, OFF, HDMI, MENU, UP, DOWN, RIGHT, OK } Command;
typedef struct {
    char id[32], device[64];
    struct sockaddr_in address;
    uint8_t mac[6];
    unsigned boot_timeout_ms;
    bool auto_hdmi;
    Command cmd;
    uint64_t queued;
} Job;
typedef struct { uint8_t key; unsigned after; } Tap;
static const Tap hdmi[] = {{0x16,300},{0x16,300},{0x16,300},{0x16,2300},
    {0x17,2000},{0x14,300},{0x17,2000},{0x14,300},{0x17,0}};
static const Tap off[] = {{0xdb,250},{0x14,250},{0x17,0}};
typedef enum { IDLE, ADV, BOOT, PRESS, HOLD, RELEASE, AFTER } Phase;
static struct {
    Phase phase;
    Job job, pending;
    bool cancel, pending_off, pressed;
    const Tap *steps;
    Tap single;
    unsigned count, step, adv_index, ready_count;
    uint64_t due, wake_start, net_deadline, boot_start, boot_deadline;
    int net;
    uint8_t packet[10];
    size_t packet_len, sent;
    bool connecting;
} s = {.net=-1};
static Job nav[NAV_MAX];
static unsigned nav_count;
static volatile sig_atomic_t running = 1;
static int ipc = -1;

static uint64_t now_ms(void) {
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC,&t);
    return (uint64_t)t.tv_sec*1000+(uint64_t)t.tv_nsec/1000000;
}
static void on_signal(int sig) { (void)sig; running=0; }
static const char *names[]={"None","Wake","PowerOn","PowerOff","InputHdmi1","PowerMenu","Up","Down","Right","OK"};
static int unix_send(const char *path, const char *msg) {
    if (!path || !*path || strlen(path)>=sizeof(((struct sockaddr_un *)0)->sun_path)) return -1;
    struct sockaddr_un a={.sun_family=AF_UNIX};
    strcpy(a.sun_path,path);
    return sendto(ipc,msg,strlen(msg),MSG_DONTWAIT,(struct sockaddr*)&a,sizeof(a))==(ssize_t)strlen(msg)?0:-1;
}
static void reply(const Job *j, bool ok, const char *reason) {
    printf("[%s] %s device=%s: %s\n",ok?"+":"-",names[j->cmd],j->device,reason);
    const char *path=getenv("HARMONY_HUB_SOCKET");
    if (ok || !j->id[0] || !path || !*path) return;
    cJSON *o=cJSON_CreateObject();
    if (!o) return;
    if (cJSON_AddStringToObject(o,"id",j->id) && cJSON_AddBoolToObject(o,"ok",ok) &&
        cJSON_AddStringToObject(o,"reason",reason)) {
        char *sjson=cJSON_PrintUnformatted(o);
        if (sjson) {
            if (unix_send(path,sjson)!=0) fprintf(stderr,"reply delivery failed\n");
            cJSON_free(sjson);
        }
    }
    cJSON_Delete(o);
}
static const cJSON *field(const cJSON *o,const char *key) { return cJSON_GetObjectItemCaseSensitive(o,key); }
static const char *str(const cJSON *o,const char *key) {
    const cJSON *v=field(o,key); return cJSON_IsString(v)?v->valuestring:NULL;
}
static bool copystr(char *out,size_t n,const char *v) {
    if (!v || strlen(v)>=n) return false;
    strcpy(out,v); return true;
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
static bool uint_field(const cJSON *o,const char *key,unsigned lo,unsigned hi,unsigned def,unsigned *out) {
    const cJSON *v=field(o,key);
    if (!v) {*out=def;return true;}
    if(cJSON_IsNumber(v)) {
        if (!(v->valuedouble>=lo&&v->valuedouble<=hi)) return false;
        *out=(unsigned)v->valuedouble; return *out==v->valuedouble;
    }
    if(cJSON_IsString(v)&&v->valuestring[0]) {
        const char *p=v->valuestring; unsigned n=0;
        for(;*p;p++){if(*p<'0'||*p>'9'||n>hi/10) return false; n=n*10+(unsigned)(*p-'0');if(n>hi)return false;}
        if(n<lo)return false;
        *out=n; return true;
    }
    return false;
}
static bool config(const cJSON *o,Job *j) {
    if(!cJSON_IsObject(o))return false;
    unsigned port;
    const char *host=str(o,"host");
    if(!host)host=str(o,"ip_address");
    if(!host||inet_pton(AF_INET,host,&j->address.sin_addr)!=1||
       !uint_field(o,"port",1,65535,9005,&port)||
       !mac_parse(str(o,"mac"),j->mac)||
       !uint_field(o,"boot_timeout_ms",2000,180000,BOOT_TIMEOUT_MS,&j->boot_timeout_ms)) return false;
    uint32_t ip=ntohl(j->address.sin_addr.s_addr);
    if(ip==0||ip==UINT32_MAX||(ip>>28)>=14) return false;
    j->address.sin_family=AF_INET;j->address.sin_port=htons((uint16_t)port);
    const cJSON *v=field(o,"auto_hdmi1");
    j->auto_hdmi=true;
    if(v) {
        if(cJSON_IsBool(v)) j->auto_hdmi=cJSON_IsTrue(v);
        else if(cJSON_IsString(v)&&(!strcmp(v->valuestring,"true")||!strcmp(v->valuestring,"1")))j->auto_hdmi=true;
        else if(cJSON_IsString(v)&&(!strcmp(v->valuestring,"false")||!strcmp(v->valuestring,"0")))j->auto_hdmi=false;
        else if(cJSON_IsNumber(v)&&(v->valuedouble==0||v->valuedouble==1))j->auto_hdmi=v->valuedouble==1;
        else return false;
    }
    return true;
}
static Command command(const char *v) {
    if(!v)return NONE;
    for(unsigned i=1;i<sizeof(names)/sizeof(*names);i++)if(!strcasecmp(v,names[i]))return (Command)i;
    if(!strcasecmp(v,"HDMI1"))return HDMI;
    if(!strcasecmp(v,"Enter")||!strcasecmp(v,"Select"))return OK;
    return NONE;
}
static bool is_nav(Command c) { return c==UP||c==DOWN||c==RIGHT||c==OK; }
static bool same_target(const Job *a,const Job *b) {
    return !strcmp(a->device,b->device)&&a->address.sin_addr.s_addr==b->address.sin_addr.s_addr&&
        a->address.sin_port==b->address.sin_port&&!memcmp(a->mac,b->mac,6);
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
static void done(bool ok,const char *reason) {
    close_net();reply(&s.job,ok,reason);s.phase=IDLE;s.pressed=false;s.cancel=false;
}
static void start(const Job *j);
static void start_steps(const Tap *steps,unsigned count) {
    s.steps=steps;s.count=count;s.step=0;s.sent=0;s.phase=PRESS;s.due=now_ms();
}
static void start(const Job *j) {
    s.job=*j;s.cancel=false;s.pressed=false;s.sent=0;
    printf("[*] %s device=%s started\n",names[j->cmd],j->device);
    switch(j->cmd) {
        case ON:case WAKE:s.phase=ADV;s.wake_start=s.due=now_ms();s.adv_index=0;break;
        case HDMI:start_steps(hdmi,sizeof(hdmi)/sizeof(*hdmi));break;
        case OFF:start_steps(off,sizeof(off)/sizeof(*off));break;
        default:
            s.single=(Tap){j->cmd==MENU?0xdb:j->cmd==UP?0x13:j->cmd==DOWN?0x14:j->cmd==RIGHT?0x16:0x17,
              j->cmd==MENU?0:120};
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
static void probe_result(bool ok) {
    close_net();
    s.connecting=false;
    if(s.cancel){done(false,"cancelled by PowerOff");return;}
    uint64_t now=now_ms();
    if(now>=s.boot_deadline){done(false,"projector readiness timeout; HDMI macro skipped");return;}
    if(ok) {
        if(++s.ready_count>=PROBE_SUCCESSES) {
            printf("[*] TCP control port reachable after %llu ms; starting HDMI macro (UI state unknown)\n",
                   (unsigned long long)(now-s.boot_start));
            start_steps(hdmi,sizeof(hdmi)/sizeof(*hdmi));
            return;
        }
    } else s.ready_count=0;
    s.due=now+PROBE_INTERVAL_MS;
    if(s.due>s.boot_deadline)s.due=s.boot_deadline;
}
static void probe_begin(void) {
    if(now_ms()>=s.boot_deadline){done(false,"projector readiness timeout; HDMI macro skipped");return;}
    s.net=socket(AF_INET,SOCK_STREAM,0);
    if(s.net<0||!fd_nonblock(s.net)){probe_result(false);return;}
    s.net_deadline=now_ms()+PROBE_CONNECT_MS;
    if(s.net_deadline>s.boot_deadline)s.net_deadline=s.boot_deadline;
    int r=connect(s.net,(struct sockaddr*)&s.job.address,sizeof(s.job.address));
    if(r==0){probe_result(true);return;}
    if(errno!=EINPROGRESS){probe_result(false);return;}
    s.connecting=true;
}
static void network_fail(const char *why) {
    /* Never retry a press (the peer may already have seen it). Try one release if
       a complete or partial press was written; no repeat of a failed release. */
    bool release=s.phase==PRESS&&(s.sent>0||s.pressed);
    close_net();
    if(release){s.pressed=true;s.cancel=true;s.phase=RELEASE;s.due=now_ms();fprintf(stderr,"press uncertain: %s; attempting release\n",why);}
    else done(false,why);
}
static void net_begin(void) {
    packet_build(s.steps[s.step].key,s.phase==PRESS);
    s.net=socket(AF_INET,SOCK_STREAM,0);
    if(s.net<0||!fd_nonblock(s.net)){network_fail("TCP socket failed");return;}
    s.net_deadline=now_ms()+TCP_MS;
    int r=connect(s.net,(struct sockaddr*)&s.job.address,sizeof(s.job.address));
    if(r<0&&errno!=EINPROGRESS){network_fail("TCP connect failed");return;}
    s.connecting=r<0;
}
static void net_progress(void) {
    if(s.phase==BOOT){
        int err=0;socklen_t n=sizeof(err);
        /* poll() may wake on failure. SO_ERROR is the connect result. */
        bool ok=now_ms()<s.net_deadline&&getsockopt(s.net,SOL_SOCKET,SO_ERROR,&err,&n)==0&&err==0;
        probe_result(ok);
        return;
    }
    if(s.connecting){
        int err=0;socklen_t n=sizeof(err);
        if(getsockopt(s.net,SOL_SOCKET,SO_ERROR,&err,&n)<0||err){network_fail("TCP connect failed");return;}
        s.connecting=false;
    }
    ssize_t n=send(s.net,s.packet+s.sent,s.packet_len-s.sent,MSG_NOSIGNAL);
    if(n<0&&(errno==EAGAIN||errno==EWOULDBLOCK||errno==EINTR))return;
    if(n<=0){network_fail("TCP write failed");return;}
    s.sent+=(size_t)n;
    if(s.sent<s.packet_len)return;
    close_net();
    if(s.phase==PRESS){s.pressed=true;s.phase=HOLD;s.due=now_ms()+HOLD_MS;}
    else {
        s.pressed=false;
        if(s.cancel){done(false,"cancelled after key release");return;}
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
        if(s.phase==BOOT){
            if(s.cancel){done(false,"cancelled by PowerOff");return;}
            if(now>=s.net_deadline)probe_result(false);
            return;
        }
        if(s.cancel&&s.phase==PRESS&&s.sent==0){done(false,"cancelled before key press");return;}
        if(now>=s.net_deadline)network_fail("TCP timeout");
        return;
    }
    if(s.phase==IDLE){
        if(s.pending_off){Job j=s.pending;s.pending_off=false;start(&j);}
        else if(nav_count){
            Job j=nav[0];memmove(nav,nav+1,(--nav_count)*sizeof(*nav));
            if(now-j.queued>1000)reply(&j,false,"navigation expired");else start(&j);
        }
        return;
    }
    if(s.cancel&&!s.pressed&&s.phase!=RELEASE){done(false,"cancelled by PowerOff");return;}
    if(now<s.due)return;
    switch(s.phase){
        case ADV:
            if(s.adv_index&&now-s.wake_start>=WAKE_MS){
                if(s.job.cmd==ON&&s.job.auto_hdmi){
                    s.phase=BOOT;s.due=s.boot_start=now;s.boot_deadline=now+s.job.boot_timeout_ms;
                    s.ready_count=0;puts("[*] wake burst submitted; probing TCP readiness");
                }
                else done(true,"wake advertisements submitted (projector state unknown)");
            }else if(!wake_send(s.adv_index,s.job.mac))done(false,"hub_btstack datagram failed");
            else{s.adv_index++;s.due=now+ADV_MS+GAP_MS;}
            break;
        case BOOT:probe_begin();break;
        case PRESS:case RELEASE:net_begin();break;
        case HOLD:s.phase=RELEASE;s.due=now;break;
        case AFTER:
            if(++s.step==s.count)done(true,"TCP packets written (projector state unknown)");
            else{s.sent=0;s.phase=PRESS;s.due=now;}
            break;
        default:break;
    }
}
static void dispatch(Job *j,bool repeat) {
    j->queued=now_ms();
    if(s.phase==IDLE&&!s.pending_off&&!nav_count){start(j);return;}
    if(!s.pending_off&&same_target(j,&s.job)&&
       ((s.job.cmd==ON&&j->cmd==HDMI&&s.job.auto_hdmi)||
        (j->cmd==s.job.cmd&&(j->cmd==ON||j->cmd==WAKE||j->cmd==OFF||j->cmd==HDMI)))){
        puts("[*] duplicate macro coalesced; no device acknowledgement");
        return;
    }
    if(s.pending_off&&j->cmd==OFF&&same_target(j,&s.pending))return;
    if(j->cmd==OFF&&same_target(j,&s.job)&&s.job.cmd!=OFF&&!s.pending_off){
        clear_nav("cancelled by PowerOff");s.pending=*j;s.pending_off=true;s.cancel=true;
        return;
    }
    /* Do not braid menu macros; while a regular key is active, queue a few short taps. */
    if(is_nav(j->cmd)&&is_nav(s.job.cmd)&&!s.pending_off&&same_target(j,&s.job)&&nav_count<NAV_MAX){
        nav[nav_count++]=*j;return;
    }
    if(repeat)return;
    reply(j,false,"busy; wait for current command or disable automatic HDMI1");
}
static void receive(void) {
    char buf[MSG_MAX+1];ssize_t n=recv(ipc,buf,MSG_MAX,MSG_DONTWAIT|MSG_TRUNC);
    if(n<=0||n>=MSG_MAX||memchr(buf,0,(size_t)n))return;
    buf[n]=0;
    if(strstr(buf,"\\u0000"))return;
    cJSON *o=cJSON_ParseWithLengthOpts(buf,(size_t)n+1,NULL,1);
    if(!cJSON_IsObject(o)){cJSON_Delete(o);return;}
    Job j={0};
    const char *id=str(o,"id"),*device=str(o,"device_id"),*action=str(o,"action"),*plugin=str(o,"plugin_id");
    if(field(o,"event")||!plugin||strcmp(plugin,ID)||!copystr(j.device,sizeof(j.device),device)||!j.device[0]||
       (id&&!copystr(j.id,sizeof(j.id),id)))goto finish;
    j.cmd=command(str(o,"command"));
    if(!action)action="tap";
    bool repeat=!strcmp(action,"repeat");
    if(!strcmp(action,"release")||(repeat&&(!is_nav(j.cmd)||j.cmd==OK)))goto finish;
    if(strcmp(action,"tap")&&strcmp(action,"press")&&!repeat){reply(&j,false,"unsupported action");goto finish;}
    if(repeat){
        const cJSON *ts=field(o,"ts");
        if(cJSON_IsNumber(ts)&&ts->valuedouble>0&&(double)now_ms()>ts->valuedouble+1000)goto finish;
    }
    if(j.cmd==NONE){reply(&j,false,"unsupported command");goto finish;}
    if(!config(field(o,"config"),&j)){reply(&j,false,"invalid IPv4/MAC/port/boot timeout/auto HDMI configuration");goto finish;}
    dispatch(&j,repeat);
finish:cJSON_Delete(o);
}
static int wait_ms(void) {
    if(s.phase==IDLE)return s.pending_off||nav_count?0:100;
    uint64_t now=now_ms(), due=s.net>=0?s.net_deadline:s.due;
    if(s.cancel&&!s.pressed&&s.net<0&&s.phase!=RELEASE)return 0;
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
        advance();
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
    clear_nav("plugin stopping");
    close(ipc);unlink(path);return 0;
}
