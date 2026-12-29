/* Include production code; mock network, clock and child system calls. */
#define _GNU_SOURCE
#define _POSIX_C_SOURCE 200809L
#include <arpa/inet.h>
#include <assert.h>
#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <sys/un.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>
static uint64_t ticks;
static int sends,replies,killed,fail_send,fail_fork,child_done,child_status;
static char json_reply[512];
static uint8_t last_packet[102];
static struct sockaddr_in last_addr;
static int test_clock(clockid_t id,struct timespec *t){(void)id;t->tv_sec=ticks/1000;t->tv_nsec=(ticks%1000)*1000000;return 0;}
static int test_sleep(const struct timespec *t,struct timespec *r){(void)r;ticks+=t->tv_sec*1000+t->tv_nsec/1000000;return 0;}
static int test_socket(int domain,int type,int proto){(void)domain;(void)type;(void)proto;return 99;}
static int test_setsockopt(int f,int l,int o,const void *v,socklen_t n){(void)f;(void)l;(void)o;(void)v;(void)n;return 0;}
static int test_close(int f){if(f==99)return 0;return close(f);}
static ssize_t test_sendto(int f,const void *p,size_t n,int flags,const struct sockaddr *a,socklen_t len){
    (void)f;(void)flags;(void)len;
    if(a->sa_family==AF_INET){assert(n==102);sends++;memcpy(last_packet,p,n);memcpy(&last_addr,a,sizeof(last_addr));if(fail_send){errno=EHOSTUNREACH;return -1;}}
    else {assert(a->sa_family==AF_UNIX&&n<sizeof(json_reply));replies++;memcpy(json_reply,p,n);json_reply[n]=0;}
    return (ssize_t)n;
}
static pid_t test_fork(void){return fail_fork?-1:123;}
static pid_t test_waitpid(pid_t p,int *status,int options){assert(p==123&&options==WNOHANG);*status=child_status;return child_done?p:0;}
static int test_kill(pid_t p,int sig){assert(p==123&&sig==SIGKILL);killed++;child_done=1;return 0;}
#define clock_gettime test_clock
#define nanosleep test_sleep
#define socket test_socket
#define setsockopt test_setsockopt
#define close test_close
#define sendto test_sendto
#define fork test_fork
#define waitpid test_waitpid
#define kill test_kill
#define main plugin_main
#include "../steam_machine.c"
#undef main
#undef close
#define KEY "AAAAC3NzaC1lZDI1NTE5AAAAIAABAgMEBQYHCAkKCwwNDg8QERITFBUWFxgZGhscHR4f"
#define CFG "\"host\":\"192.0.2.42\",\"mac\":\"02:11:22:33:44:55\",\"host_key\":\"" KEY "\""
static int msg(Job *j,const char *cmd,const char *action,const char *cfg){
    char b[2048];int n=snprintf(b,sizeof(b),"{\"id\":\"42\",\"plugin_id\":\"steam-machine\",\"device_id\":\"7\",\"command\":\"%s\",\"action\":\"%s\",\"config\":{%s}}",cmd,action,cfg);
    assert(n>0&&(size_t)n<sizeof(b));return parse(b,j);
}
static void expect_reply(bool ok,const char *why){
    cJSON *o=cJSON_Parse(json_reply);assert(o);
    assert(!strcmp(str(o,"id"),"42"));
    assert(ok?cJSON_IsTrue(field(o,"ok")):cJSON_IsFalse(field(o,"ok")));
    assert(strstr(str(o,"reason"),why));cJSON_Delete(o);
}
int main(void){
    Job j;setenv("HARMONY_HUB_SOCKET","/fake/hub.sock",1);
    assert(msg(&j,"PowerOn","tap","\"mac\":\"02:11:22:33:44:55\",\"broadcast\":\"192.0.2.255\"")==1);
    assert(j.command==WAKE&&j.mac[0]==0x02&&j.mac[5]==0x55);
    assert(wake(&j)==0&&sends==3&&ticks==40);
    assert(last_addr.sin_port==htons(9)&&last_addr.sin_addr.s_addr==inet_addr("192.0.2.255"));
    for(int i=0;i<6;i++)assert(last_packet[i]==255);
    for(int i=0;i<16;i++)assert(!memcmp(last_packet+6+i*6,j.mac,6));
    puts("PASS exact 102-byte magic packet, 3 sends, UDP 9, broadcast and pacing");
    fail_send=1;dispatch(&j);expect_reply(false,"Wake-on-LAN");fail_send=0;
    puts("PASS Wake-on-LAN failure");
    assert(msg(&j,"PowerOn","repeat",CFG)==0&&msg(&j,"PowerOff","release",CFG)==0);
    assert(msg(&j,"PowerToggle","tap",CFG)==-1&&parse("{bad",&j)==0);
    assert(msg(&j,"PowerOn","tap","\"mac\":\"ff:ff:ff:ff:ff:ff\"")==-1);
    assert(msg(&j,"PowerOn","tap","\"mac\":\"00:00:00:00:00:00\"")==-1);
    assert(msg(&j,"PowerOn","tap","\"mac\":\"02:11:22:33:44:55\",\"broadcast\":\"bad\"")==-1);
    puts("PASS action filtering and invalid MAC/broadcast rejection");
    assert(msg(&j,"PowerOff","tap",CFG)==1&&j.command==SUSPEND&&j.port==22&&!strcmp(j.user,"deck"));
    assert(msg(&j,"Suspend","press",CFG ",\"port\":\"2222\",\"username\":\"steam\"")==1&&j.port==2222&&!strcmp(j.user,"steam"));
    assert(msg(&j,"PowerOff","tap",CFG ",\"username\":\"root\"")==-1);
    assert(msg(&j,"PowerOff","tap",CFG ",\"username\":\"deck;id\"")==-1);
    assert(msg(&j,"PowerOff","tap",CFG ",\"port\":65536")==-1);
    assert(msg(&j,"PowerOff","tap","\"host\":\"-oProxyCommand=bad\",\"host_key\":\"" KEY "\"")==-1);
    assert(msg(&j,"PowerOff","tap","\"host\":\"192.0.2.42\",\"host_key\":\"bad\"")==-1);
    assert(!host_key_valid("AAAAC3NzaC1lZDI1NTE5AAAAJAABAgMEBQYHCAkKCwwNDg8QERITFBUWFxgZGhscHR4f"));
    puts("PASS safe IPv4/user/port/host key validation, defaults, injection rejection");
    assert(msg(&j,"PowerOff","tap",CFG)==1);
    char path[]="/tmp/steam-test-XXXXXX";assert(mkdtemp(path));setenv("HARMONY_PLUGIN_DATA",path,1);
    char key[512],ssh[512],known[512],priv[512];
    assert(!pin_host(path,&j,key));
    snprintf(ssh,sizeof(ssh),"%s/.ssh",path);
    snprintf(priv,sizeof(priv),"%s/.ssh/id_ed25519",path);
    snprintf(known,sizeof(known),"%s/.ssh/known_hosts",path);
    FILE *f=fopen(priv,"w");assert(f);fputs("test placeholder, not a real key",f);fclose(f);
    assert(chmod(priv,0644)==0&&!pin_host(path,&j,key));
    assert(chmod(priv,0600)==0&&pin_host(path,&j,key)&&!strcmp(priv,key));
    f=fopen(known,"r");assert(f);char line[256];assert(fgets(line,sizeof(line),f));fclose(f);
    assert(!strcmp(line,"192.0.2.42 ssh-ed25519 " KEY "\n"));
    struct stat before,after,dir_before,dir_after,ssh_before,ssh_after;
    assert(stat(known,&before)==0&&stat(path,&dir_before)==0&&stat(ssh,&ssh_before)==0);
    assert(pin_host(path,&j,key)&&stat(known,&after)==0);
    assert(stat(path,&dir_after)==0&&stat(ssh,&ssh_after)==0);
    assert(before.st_ino==after.st_ino&&before.st_mtim.tv_sec==after.st_mtim.tv_sec&&
           before.st_mtim.tv_nsec==after.st_mtim.tv_nsec&&before.st_ctim.tv_sec==after.st_ctim.tv_sec&&
           before.st_ctim.tv_nsec==after.st_ctim.tv_nsec);
    assert(dir_before.st_ctim.tv_sec==dir_after.st_ctim.tv_sec&&dir_before.st_ctim.tv_nsec==dir_after.st_ctim.tv_nsec&&
           ssh_before.st_ctim.tv_sec==ssh_after.st_ctim.tv_sec&&ssh_before.st_ctim.tv_nsec==ssh_after.st_ctim.tv_nsec);
    puts("PASS unchanged pin preserves file inode/timestamps and directory metadata");
    j.host_key[67]='A';assert(pin_host(path,&j,key)&&stat(known,&after)==0&&before.st_ino!=after.st_ino);
    f=fopen(known,"r");assert(f&&fgets(line,sizeof(line),f));fclose(f);assert(strstr(line,j.host_key));
    j.host_key[67]='f';assert(pin_host(path,&j,key));
    assert(chmod(known,0644)==0&&pin_host(path,&j,key)&&stat(known,&after)==0&&(after.st_mode&07777)==0600);
    char target[512];snprintf(target,sizeof(target),"%s/untouched",path);
    f=fopen(target,"w");assert(f);fputs("untouched",f);fclose(f);
    assert(unlink(known)==0&&symlink(target,known)==0&&pin_host(path,&j,key));
    assert(lstat(known,&after)==0&&S_ISREG(after.st_mode));
    f=fopen(target,"r");assert(f&&fgets(line,sizeof(line),f));fclose(f);assert(!strcmp(line,"untouched"));unlink(target);
    assert(unlink(known)==0&&mkfifo(known,0600)==0&&pin_host(path,&j,key));
    assert(lstat(known,&after)==0&&S_ISREG(after.st_mode));
    puts("PASS changed pin/mode, symlink and FIFO safely replaced");
    assert(unlink(priv)==0&&symlink(known,priv)==0&&!pin_host(path,&j,key));unlink(priv);
    f=fopen(priv,"w");assert(f);fputs("placeholder",f);fclose(f);assert(chmod(priv,0600)==0);
    puts("PASS host pin atomic file, missing key, permissions and symlink rejection");
    assert(start_suspend(&j)==0&&child==123);
    dispatch(&j);expect_reply(false,"already in progress");
    child_done=1;child_status=0;child_step();assert(!child);expect_reply(true,"not verified");
    puts("PASS SSH child success and busy refusal");
    child_done=0;assert(start_suspend(&j)==0);child_done=1;child_status=255<<8;child_step();assert(!child);expect_reply(false,"SSH suspend failed");
    puts("PASS SSH failure is not treated as successful suspend");
    child_done=0;assert(start_suspend(&j)==0);ticks+=SSH_DEADLINE_MS;child_step();assert(!child&&killed==1);expect_reply(false,"timeout");
    puts("PASS SSH hard deadline, child killed/reaped, no retry");
    fail_fork=1;dispatch(&j);expect_reply(false,"fork failed");fail_fork=0;
    puts("PASS SSH fork failure");
    unlink(priv);unlink(known);rmdir(ssh);rmdir(path);
    puts("ALL SIMULATION TESTS PASSED");return 0;
}
