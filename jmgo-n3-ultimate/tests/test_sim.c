/* Virtual-clock and syscall simulation of the production event-loop state machine.
 * No sockets or actual device required. Includes the exact production implementation. */
#define _POSIX_C_SOURCE 200809L
#include <arpa/inet.h>
#include <assert.h>
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <time.h>
#include <unistd.h>
static uint64_t clock_ms;
static const char *input;
static char ads[64][80], responses[64][384];
static uint64_t adtime[64], write_time[128];
static uint8_t packets[128][10];
static size_t lengths[128];
static unsigned ad_count, reply_count, write_count;
static int fail_adv, fail_connect, fail_write, partial_write, pending_connect, so_error, close_count, opens, fds;
static uint8_t staging[10];
static size_t staged;
static int sim_clock(clockid_t id,struct timespec *t){(void)id;t->tv_sec=clock_ms/1000;t->tv_nsec=(clock_ms%1000)*1000000;return 0;}
static int sim_socket(int a,int b,int c){(void)a;(void)b;(void)c;opens++;staged=0;return ++fds;}
static int sim_fcntl(int fd,int cmd,...){(void)fd;(void)cmd;return 0;}
static int sim_connect(int fd,const struct sockaddr *a,socklen_t n){(void)fd;(void)a;(void)n;if(fail_connect){errno=ECONNREFUSED;return -1;}if(pending_connect){errno=EINPROGRESS;return -1;}return 0;}
static int sim_getsockopt(int fd,int a,int b,void *v,socklen_t *n){(void)fd;(void)a;(void)b;(void)n;*(int*)v=so_error;return 0;}
static ssize_t sim_send(int fd,const void *p,size_t n,int flags){
    (void)fd;(void)flags;
    if(fail_write){errno=EPIPE;return -1;}
    if(partial_write&&n>1)n=1;
    assert(staged+n<=sizeof(staging));
    memcpy(staging+staged,p,n);staged+=n;
    return (ssize_t)n;
}
static int sim_close(int fd){
    (void)fd;close_count++;
    if(staged){assert(write_count<128);memcpy(packets[write_count],staging,staged);lengths[write_count]=staged;write_time[write_count++]=clock_ms;staged=0;}
    return 0;
}
static ssize_t sim_sendto(int fd,const void *p,size_t n,int flags,const struct sockaddr *a,socklen_t len){
    (void)fd;(void)flags;(void)len;
    if(!strcmp(((const struct sockaddr_un*)a)->sun_path,"/tmp/hub_btstack.sock")){
        if(fail_adv){errno=ENOENT;return -1;}
        assert(ad_count<64&&n<80);memcpy(ads[ad_count],p,n);ads[ad_count][n]=0;adtime[ad_count++]=clock_ms;
    }else{assert(reply_count<64&&n<384);memcpy(responses[reply_count],p,n);responses[reply_count++][n]=0;}
    return (ssize_t)n;
}
static ssize_t sim_recv(int fd,void *p,size_t n,int flags){(void)fd;(void)flags;size_t len=strlen(input);memcpy(p,input,len<n?len:n);return (ssize_t)len;}
#define clock_gettime sim_clock
#define socket sim_socket
#define fcntl sim_fcntl
#define connect sim_connect
#define getsockopt sim_getsockopt
#define send sim_send
#define close sim_close
#define sendto sim_sendto
#define recv sim_recv
#define main plugin_main
#include "../jmgo.c"
#undef main
#include "ble_adv_payload.h"
static void reset(void){
    memset(&s,0,sizeof(s));s.net=-1;nav_count=0;clock_ms=100;
    ad_count=reply_count=write_count=0;fail_adv=fail_connect=fail_write=partial_write=pending_connect=so_error=0;
    close_count=opens=fds=0;staged=0;ipc=99;
}
static void cmd(const char *c,const char *id,const char *action,const char *cfg){
    char b[1024];
    snprintf(b,sizeof(b),"{\"id\":\"%s\",\"plugin_id\":\"%s\",\"device_id\":\"7\",\"command\":\"%s\",\"action\":\"%s\",\"ts\":%llu,\"config\":{%s}}",id,ID,c,action,(unsigned long long)clock_ms,cfg);
    input=b;receive();
}
#define CFG "\"host\":\"192.0.2.3\",\"mac\":\"02:11:22:33:44:55\""
#define CFGALT "\"host\":\"192.0.2.3\",\"mac\":\"11:22:33:44:55:66\""
static void step(void){
    advance();
    if(s.net>=0){net_progress();return;}
    if(s.phase!=IDLE&&s.due>clock_ms)clock_ms=s.due;
}
static void drain(void){
    unsigned limit=10000;
    while((s.phase!=IDLE||nav_count||s.pending_off)&&limit--)step();
    assert(limit);
}
static void expect_reply(unsigned i,const char *id,const char *reason){
    assert(i<reply_count);
    cJSON *j=cJSON_Parse(responses[i]);assert(j&&cJSON_IsFalse(field(j,"ok")));
    assert(!strcmp(str(j,"id"),id));assert(strstr(str(j,"reason"),reason));cJSON_Delete(j);
}
static void expect_key(unsigned i,uint8_t key){
    assert(i+1<write_count);
    uint8_t normal[]={8,0x12,6,0x0a,4,8,key,0x10,1};
    uint8_t menu[]={9,0x12,7,0x0a,5,8,0xdb,0x0f,0x10,1};
    uint8_t *p=key==0xdb?menu:normal;size_t n=key==0xdb?sizeof(menu):sizeof(normal);
    assert(lengths[i]==n&&lengths[i+1]==n&&!memcmp(packets[i],p,n));
    p[n-1]=0;assert(!memcmp(packets[i+1],p,n));
    assert(write_time[i+1]-write_time[i]==120);
}
static void expect_hdmi(unsigned offset){
    const uint8_t seq[]={0x16,0x16,0x16,0x16,0x17,0x14,0x17,0x14,0x17};
    const unsigned delays[]={300,300,300,2300,2000,300,2000,300};
    for(unsigned i=0;i<9;i++){
        expect_key(offset+i*2,seq[i]);
        if(i<8)assert(write_time[offset+i*2+2]-write_time[offset+i*2+1]==delays[i]);
    }
}
static void expect_wake(const char *rev){
    assert(ad_count==29);
    for(unsigned i=0;i<29;i++){
        char expected[80];snprintf(expected,sizeof(expected),"adv 0FFF4600%02X%sFFFFFFFFFF 250\n",i%5+1,rev);
        assert(!strcmp(ads[i],expected));
        uint8_t parsed[BLE_ADV_MAX_LEN];const char *end=NULL;
        assert(ble_adv_parse_hex(ads[i]+4,parsed,&end)==16);
        assert(!strcmp(end," 250\n")&&parsed[0]==15&&parsed[1]==255);
        if(i)assert(adtime[i]-adtime[i-1]==280);
    }
}
int main(void){
    setenv("HARMONY_HUB_SOCKET","/fake/hub.sock",1);
    reset();cmd("Wake","w","press",CFGALT);cmd("Wake","r","repeat",CFGALT);cmd("Wake","x","release",CFGALT);drain();
    expect_wake("665544332211");assert(!write_count&&!reply_count);puts("PASS wake bytes, reversed MAC, pacing, one-shot");
    reset();cmd("PowerOn","w","tap",CFG ",\"boot_delay_ms\":60000");cmd("InputHdmi1","h","tap",CFG);drain();
    expect_wake("554433221102");expect_hdmi(0);assert(write_count==18&&!reply_count);
    assert(write_time[0]-adtime[28]==1280&&opens==20&&close_count==20);puts("PASS PowerOn readiness, no probe payload, legacy delay ignored, duplicate suppression");
    reset();cmd("PowerOn","w","tap",CFG);while(s.phase!=BOOT)step();
    fail_connect=1;step();step();assert(s.ready_count==0&&!write_count);
    fail_connect=0;step();assert(s.ready_count==1&&!write_count);
    fail_connect=1;step();assert(s.ready_count==0&&!write_count);
    fail_connect=0;step();assert(s.ready_count==1&&!write_count);
    step();assert(s.phase==PRESS&&!write_count);drain();expect_hdmi(0);
    assert(opens==24&&write_count==18);puts("PASS delayed and intermittent readiness resets consecutive successes");
    reset();cmd("PowerOn","w","tap",CFG ",\"boot_timeout_ms\":3500");while(s.phase!=BOOT)step();
    fail_connect=1;drain();expect_reply(0,"w","readiness timeout");
    assert(!write_count&&s.phase==IDLE&&clock_ms-s.boot_start==3500&&opens==4);
    puts("PASS readiness timeout without sending keys");
    reset();cmd("PowerOn","w","tap",CFG);while(s.phase!=BOOT)step();
    pending_connect=1;advance();assert(s.net>=0);
    clock_ms+=PROBE_CONNECT_MS;advance();assert(s.net<0&&!s.ready_count);
    clock_ms=s.due;advance();assert(s.net>=0);
    so_error=ECONNREFUSED;net_progress();assert(s.net<0&&!s.ready_count);
    so_error=0;clock_ms=s.due;step();assert(s.ready_count==1&&!write_count);
    clock_ms=s.due;step();assert(s.phase==PRESS&&!write_count);
    drain();expect_hdmi(0);assert(write_count==18&&opens==22);
    puts("PASS nonblocking readiness timeout, SO_ERROR, recovery");
    reset();cmd("PowerOn","w","tap",CFG ",\"boot_timeout_ms\":2500");while(s.phase!=BOOT)step();
    pending_connect=1;advance();assert(s.net>=0);
    clock_ms+=PROBE_CONNECT_MS;advance();clock_ms=s.due;advance();
    assert(s.net>=0);clock_ms=s.net_deadline;advance();
    expect_reply(0,"w","readiness timeout");assert(s.net<0&&!write_count&&clock_ms-s.boot_start==2500);
    puts("PASS readiness deadline even with stalled connection");
    reset();cmd("PowerOn","w","tap",CFG);while(s.phase!=BOOT)step();pending_connect=1;
    advance();assert(s.net>=0);cmd("PowerOff","o","tap",CFG);advance();
    assert(s.phase==IDLE&&s.net<0);pending_connect=0;drain();expect_reply(0,"w","cancelled");
    assert(write_count==6);expect_key(0,0xdb);puts("PASS PowerOff closes in-flight probe before off macro");
    reset();cmd("PowerOn","w","tap",CFG ",\"auto_hdmi1\":false");drain();expect_wake("554433221102");assert(!write_count);
    puts("PASS wake-only PowerOn");
    reset();cmd("InputHdmi1","h","tap",CFG);partial_write=1;pending_connect=1;drain();expect_hdmi(0);assert(write_count==18&&opens==18&&close_count==18);puts("PASS HDMI steps, partial writes, nonblocking connect");
    reset();cmd("PowerOff","o","press",CFG);cmd("PowerOff","r","repeat",CFG);drain();
    assert(write_count==6);expect_key(0,0xdb);expect_key(2,0x14);expect_key(4,0x17);
    assert(write_time[2]-write_time[1]==250&&write_time[4]-write_time[3]==250);puts("PASS PowerOff macro");
    reset();cmd("PowerOn","w","tap",CFG);while(s.phase!=BOOT)step();
    cmd("Up","busy","tap",CFG);expect_reply(0,"busy","busy");
    cmd("PowerOff","o","tap",CFG);drain();expect_reply(1,"w","cancelled");assert(write_count==6);expect_key(0,0xdb);
    puts("PASS responsive boot wait, cancellation, no stale HDMI");
    reset();cmd("InputHdmi1","h","tap",CFG);step();assert(s.phase==HOLD);
    cmd("PowerOff","o","tap",CFG);drain();expect_reply(0,"h","cancelled");expect_key(0,0x16);expect_key(2,0xdb);
    assert(write_count==8);puts("PASS macro cancellation preserves key release");
    reset();cmd("Up","u","press",CFG);cmd("Down","d","repeat",CFG);cmd("OK","r","repeat",CFG);cmd("Up","x","release",CFG);drain();
    assert(write_count==4);expect_key(0,0x13);expect_key(2,0x14);puts("PASS navigation queue and repeat filtering");
    reset();cmd("Up","u","tap",CFG);for(unsigned i=0;i<8;i++)cmd("Right","r","tap",CFG);
    assert(nav_count==NAV_MAX&&reply_count==4);drain();assert(write_count<=10);puts("PASS bounded navigation queue");
    reset();cmd("Up","bad","tap",CFG ",\"port\":65536");expect_reply(0,"bad","invalid");
    cmd("Up","bad2","tap","\"host\":\"x\",\"mac\":\"02:11:22:33:44:55\"");expect_reply(1,"bad2","invalid");
    cmd("Left","bad3","tap",CFG);expect_reply(2,"bad3","unsupported");
    cmd("Up","bad4","tap",CFG ",\"boot_timeout_ms\":999");expect_reply(3,"bad4","invalid");
    input="{not json";receive();input="{\"event\":\"command_sent\"}";receive();assert(s.phase==IDLE&&!write_count);
    puts("PASS malformed input and invalid configuration");
    reset();fail_adv=1;cmd("Wake","a","tap",CFG);drain();expect_reply(0,"a","hub_btstack");assert(!ad_count);
    fail_adv=0;fail_connect=1;cmd("PowerOff","c","tap",CFG);drain();expect_reply(1,"c","TCP connect");assert(!write_count);
    fail_connect=0;fail_write=1;cmd("InputHdmi1","f","tap",CFG);drain();expect_reply(2,"f","TCP write");assert(!write_count);
    fail_write=0;cmd("OK","ok","tap",CFG);drain();expect_key(0,0x17);puts("PASS BLE and TCP failures, macro abort, recovery");
    reset();pending_connect=1;cmd("Up","timeout","tap",CFG);advance();assert(s.net>=0);clock_ms+=TCP_MS;advance();
    expect_reply(0,"timeout","timeout");assert(s.phase==IDLE);puts("PASS nonblocking TCP deadline");
    reset();cmd("Up","u","tap",CFG);partial_write=1;advance();net_progress();assert(s.sent==1);fail_write=1;net_progress();assert(s.phase==RELEASE);fail_write=0;drain();
    assert(write_count==2&&lengths[0]==1&&packets[1][8]==0);expect_reply(0,"u","cancelled");puts("PASS partial press failure attempts release");
    puts("ALL SIMULATION TESTS PASSED");return 0;
}
