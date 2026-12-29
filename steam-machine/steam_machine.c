/* Harmony-NG local Steam Machine power plugin. See README for key provisioning.
 * Client subprocess is fixed-argv, never a shell. Only the one suspend command
 * is allowed. Pairing state lives in HARMONY_PLUGIN_DATA, not the plugin dir. */
#define _GNU_SOURCE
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
#include <sys/types.h>
#include <sys/un.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>
#include "cJSON.h"

#define ID "steam-machine"
#define MAX_MSG 4096
#define SSH_DEADLINE_MS 4500
#define SUSPEND_CMD "/usr/bin/sudo -n /usr/bin/systemctl suspend"
#ifndef DBCLIENT
#define DBCLIENT "./bin/dbclient"
#endif

typedef enum { UNKNOWN, WAKE, SUSPEND } Command;
typedef struct {
    char id[64], host[16], broadcast[16], user[33], host_key[69];
    uint8_t mac[6];
    unsigned port;
    Command command;
} Job;
static volatile sig_atomic_t running=1;
static int ipc=-1;
static pid_t child=0;
static uint64_t deadline;
static Job active;
static void stop(int sig){(void)sig;running=0;}
static uint64_t now_ms(void){
    struct timespec t;clock_gettime(CLOCK_MONOTONIC,&t);
    return (uint64_t)t.tv_sec*1000+(uint64_t)t.tv_nsec/1000000;
}
static const cJSON *field(const cJSON *o,const char *k){return cJSON_GetObjectItemCaseSensitive(o,k);}
static const char *str(const cJSON *o,const char *k){const cJSON *v=field(o,k);return cJSON_IsString(v)?v->valuestring:NULL;}
static bool copy(char *d,size_t n,const char *v){if(!v||strlen(v)>=n)return false;strcpy(d,v);return true;}
static int hex(char c){if(c>='0'&&c<='9')return c-'0';if(c>='a'&&c<='f')return c-'a'+10;if(c>='A'&&c<='F')return c-'A'+10;return -1;}
static bool mac_parse(const char *v,uint8_t mac[6]){
    if(!v||strlen(v)!=17)return false;
    unsigned any=0;
    for(unsigned i=0;i<6;i++){
        int a=hex(v[3*i]),b=hex(v[3*i+1]);
        if(a<0||b<0||(i<5&&v[3*i+2]!=':'))return false;
        any|=(mac[i]=(uint8_t)(a*16+b));
    }
    return any!=0 && !(mac[0]&1); /* unicast, neither zero nor broadcast */
}
static bool ipv4(const char *v,bool unicast){
    struct in_addr ip;
    if(!v||inet_pton(AF_INET,v,&ip)!=1)return false;
    uint32_t n=ntohl(ip.s_addr);
    return n!=0 && (unicast ? (n>>28)<14 : ((n>>28)<14||n==UINT32_MAX));
}
static bool username(const char *v){
    if(!v||!*v||strlen(v)>32||!strcmp(v,"root"))return false;
    if(!((v[0]>='a'&&v[0]<='z')||v[0]=='_'))return false;
    for(const char *p=v;*p;p++)if(!((*p>='a'&&*p<='z')||(*p>='0'&&*p<='9')||*p=='_'||*p=='-'))return false;
    return true;
}
static bool host_key_valid(const char *s){
    /* SSH Ed25519 wire blob: uint32(11), "ssh-ed25519", uint32(32), 32 bytes.
     * 51 bytes encode as 68 base64 chars with no padding. Check the entire
     * alphabet and encoded fixed prefix (last encoded sextet overlaps key).
     * The client subsequently verifies the complete host signature/key. */
    if(!s||strlen(s)!=68||strncmp(s,"AAAAC3NzaC1lZDI1NTE5AAAAI",25))return false;
    for(const char *p=s;*p;p++)if(!((*p>='A'&&*p<='Z')||(*p>='a'&&*p<='z')||(*p>='0'&&*p<='9')||*p=='+'||*p=='/'))return false;
    return true;
}
static bool port_parse(const cJSON *o,unsigned *p){
    const cJSON *v=field(o,"port");if(!v){*p=22;return true;}
    if(cJSON_IsNumber(v)&&v->valuedouble>=1&&v->valuedouble<=65535){
        *p=(unsigned)v->valuedouble;return *p==v->valuedouble;
    }
    if(cJSON_IsString(v)&&v->valuestring[0]){
        unsigned n=0;
        for(const char *s=v->valuestring;*s;s++){
            if(*s<'0'||*s>'9'||n>6553)return false;
            n=n*10+(unsigned)(*s-'0');if(n>65535)return false;
        }
        if(n){*p=n;return true;}
    }
    return false;
}
/* Returns 0 for noncommands/release/repeat, -1 for a recognized invalid
 * request, and 1 for a complete valid request. No dependence on key order. */
static int parse(const char *raw,Job *j){
    memset(j,0,sizeof(*j));
    if(strstr(raw,"\\u0000"))return 0;
    cJSON *o=cJSON_ParseWithOpts(raw,NULL,1);
    if(!cJSON_IsObject(o)){cJSON_Delete(o);return 0;}
    int result=0;
    const char *plugin=str(o,"plugin_id"),*action=str(o,"action"),*cmd=str(o,"command"),*id=str(o,"id");
    if(field(o,"event")||!plugin||strcmp(plugin,ID)||!cmd||
       (id&&!copy(j->id,sizeof(j->id),id)))goto done;
    if(action&&strcmp(action,"tap")&&strcmp(action,"press"))goto done;
    result=-1;
    if(!strcasecmp(cmd,"PowerOn")||!strcasecmp(cmd,"Wake"))j->command=WAKE;
    else if(!strcasecmp(cmd,"PowerOff")||!strcasecmp(cmd,"Suspend"))j->command=SUSPEND;
    else goto done;
    const cJSON *cfg=field(o,"config");
    if(!cJSON_IsObject(cfg))goto done;
    if(j->command==WAKE){
        const char *b=str(cfg,"broadcast");
        if(!b||!*b)b="255.255.255.255";
        if(!mac_parse(str(cfg,"mac"),j->mac)||!ipv4(b,false)||!copy(j->broadcast,sizeof(j->broadcast),b))goto done;
    } else {
        const char *host=str(cfg,"host"),*u=str(cfg,"username"),*key=str(cfg,"host_key");
        if(!u||!*u)u="deck";
        if(!ipv4(host,true)||!username(u)||!host_key_valid(key)||!port_parse(cfg,&j->port)||
           !copy(j->host,sizeof(j->host),host)||!copy(j->user,sizeof(j->user),u)||!copy(j->host_key,sizeof(j->host_key),key))goto done;
    }
    result=1;
done:cJSON_Delete(o);return result;
}
static void reply(const Job *j,bool ok,const char *reason){
    printf("[%s] %s: %s\n",ok?"+":"-",j->command==WAKE?"PowerOn":j->command==SUSPEND?"PowerOff":"command",reason);
    const char *p=getenv("HARMONY_HUB_SOCKET");
    if(!j->id[0]||!p||!*p||strlen(p)>=sizeof(((struct sockaddr_un*)0)->sun_path))return;
    cJSON *o=cJSON_CreateObject();
    if(!o)return;
    if(cJSON_AddStringToObject(o,"id",j->id)&&cJSON_AddBoolToObject(o,"ok",ok)&&cJSON_AddStringToObject(o,"reason",reason)){
        char *b=cJSON_PrintUnformatted(o);
        if(b){
            struct sockaddr_un a={.sun_family=AF_UNIX};strcpy(a.sun_path,p);
            (void)sendto(ipc,b,strlen(b),MSG_DONTWAIT,(struct sockaddr*)&a,sizeof(a));cJSON_free(b);
        }
    }
    cJSON_Delete(o);
}
static void magic_packet(const uint8_t mac[6],uint8_t packet[102]){
    memset(packet,0xff,6);for(unsigned i=0;i<16;i++)memcpy(packet+6+6*i,mac,6);
}
static int wake(const Job *j){
    struct sockaddr_in addr={.sin_family=AF_INET,.sin_port=htons(9)};
    if(inet_pton(AF_INET,j->broadcast,&addr.sin_addr)!=1)return -1;
    int fd=socket(AF_INET,SOCK_DGRAM,0);if(fd<0)return -1;
    int one=1;
    if(setsockopt(fd,SOL_SOCKET,SO_BROADCAST,&one,sizeof(one))<0){close(fd);return -1;}
    uint8_t bytes[102];magic_packet(j->mac,bytes);
    unsigned sent=0;
    for(unsigned i=0;i<3&&running;i++){
        if(sendto(fd,bytes,sizeof(bytes),MSG_DONTWAIT,(struct sockaddr*)&addr,sizeof(addr))==(ssize_t)sizeof(bytes))sent++;
        if(i<2){struct timespec gap={.tv_nsec=20000000};nanosleep(&gap,NULL);}
    }
    close(fd);return sent?0:-1;
}
static bool private_dir(const char *p){
    struct stat st;
    if(mkdir(p,0700)<0&&errno!=EEXIST)return false;
    if(lstat(p,&st)<0||!S_ISDIR(st.st_mode)||st.st_uid!=geteuid())return false;
    return (st.st_mode&07777)==0700||chmod(p,0700)==0;
}
static bool private_key(const char *p){
    struct stat st;
    return lstat(p,&st)==0&&S_ISREG(st.st_mode)&&st.st_uid==geteuid()&&
        (st.st_mode&077)==0&&st.st_size>0;
}
/* Avoid rewriting flash when the existing pin is already exact and private.
 * Never follow links or wait on a FIFO. O_NOATIME avoids access-time writes on
 * Linux filesystems that support it; the file must be owned by the plugin UID. */
static bool pin_matches(const char *path,const char *expected,size_t len){
    int flags=O_RDONLY|O_NOFOLLOW|O_NONBLOCK|O_CLOEXEC;
#ifdef O_NOATIME
    flags|=O_NOATIME;
#endif
    int fd=open(path,flags);
    if(fd<0)return false;
    struct stat st;
    char actual[128];size_t used=0;
    bool match=fstat(fd,&st)==0&&S_ISREG(st.st_mode)&&st.st_uid==geteuid()&&
        (st.st_mode&07777)==0600&&st.st_size==(off_t)len&&len<sizeof(actual);
    while(match&&used<=len){
        ssize_t n=read(fd,actual+used,len+1-used);
        if(n<0&&errno==EINTR)continue;
        if(n<0){match=false;break;}
        if(!n)break;
        used+=(size_t)n;
    }
    match=match&&used==len&&!memcmp(actual,expected,len);
    close(fd);return match;
}
/* Generate the known_hosts pin solely from configured public key. An unchanged
 * pin stays untouched; changed/unsafe files are atomically replaced, never
 * followed. No TOFU or password fallback. Intentionally single-target. */
static bool pin_host(const char *dir,const Job *j,char keypath[512]){
    char sshdir[512],known[512],tmp[512];
    int n=snprintf(sshdir,sizeof(sshdir),"%s/.ssh",dir);
    if(n<0||(size_t)n>=sizeof(sshdir)||!private_dir(dir)||!private_dir(sshdir))return false;
    n=snprintf(keypath,512,"%s/id_ed25519",sshdir);
    if(n<0||n>=512||!private_key(keypath))return false;
    n=snprintf(known,sizeof(known),"%s/known_hosts",sshdir);
    if(n<0||(size_t)n>=sizeof(known))return false;
    char expected[128];
    int len=snprintf(expected,sizeof(expected),"%s ssh-ed25519 %s\n",j->host,j->host_key);
    if(len<0||(size_t)len>=sizeof(expected))return false;
    if(pin_matches(known,expected,(size_t)len))return true;
    n=snprintf(tmp,sizeof(tmp),"%s/known_hosts.XXXXXX",sshdir);
    if(n<0||(size_t)n>=sizeof(tmp))return false;
    int fd=mkstemp(tmp);if(fd<0)return false;
    FILE *f=fdopen(fd,"w");if(!f){close(fd);unlink(tmp);return false;}
    bool ok=fwrite(expected,1,(size_t)len,f)==(size_t)len;
    if(fclose(f)!=0)ok=false;
    if(ok&&rename(tmp,known)==0)return true;
    unlink(tmp);return false;
}
static int start_suspend(const Job *j){
    const char *dir=getenv("HARMONY_PLUGIN_DATA");
    if(!dir||!*dir)dir="/data/harmony/plugin-data/" ID;
    if(dir[0]!='/'||strlen(dir)>450)return -1;
    char key[512],target[64],port[8];
    if(!pin_host(dir,j,key))return -2;
    snprintf(target,sizeof(target),"%s@%s",j->user,j->host);
    snprintf(port,sizeof(port),"%u",j->port);
    pid_t p=fork();
    if(p<0)return -3;
    if(p==0){
        if(setenv("HOME",dir,1)!=0)_exit(126);
        unsetenv("SSH_AUTH_SOCK");
        unsetenv("SSH_ASKPASS");
        if(ipc>=0)close(ipc);
        int null=open("/dev/null",O_RDONLY);
        if(null<0||dup2(null,STDIN_FILENO)<0)_exit(126);
        if(null!=STDIN_FILENO)close(null);
        execl(DBCLIENT,"dbclient","-T","-o","BatchMode=yes","-o","StrictHostKeyChecking=yes",
              "-i",key,"-p",port,"-M","4",target,SUSPEND_CMD,(char*)NULL);
        _exit(127);
    }
    child=p;active=*j;deadline=now_ms()+SSH_DEADLINE_MS;return 0;
}
static void stop_child(void){
    if(child<=0)return;
    kill(child,SIGKILL);
    /* Reap only our own child. SIGKILL cannot be ignored; don't allow the
     * parent to wait indefinitely (the Hub supervisor also tracks helpers). */
    for(unsigned i=0;i<10;i++){
        int status;pid_t r=waitpid(child,&status,WNOHANG);
        if(r==child||(r<0&&errno==ECHILD))break;
        struct timespec gap={.tv_nsec=10000000};nanosleep(&gap,NULL);
    }
    child=0;
}
static void child_step(void){
    if(child<=0)return;
    int status=0;pid_t r=waitpid(child,&status,WNOHANG);
    if(r==child){
        child=0;
        if(WIFEXITED(status)&&WEXITSTATUS(status)==0)reply(&active,true,"SSH accepted suspend; power state not verified");
        else reply(&active,false,"SSH suspend failed or disconnected; check log and actual power state");
    } else if(r<0&&errno!=EINTR){
        child=0;reply(&active,false,"SSH child unavailable; power state unknown");
    } else if(now_ms()>=deadline){
        stop_child();reply(&active,false,"SSH suspend timeout; power state unknown (no retry)");
    }
}
static void dispatch(const Job *j){
    if(child){reply(j,false,"suspend already in progress; retry only after checking power state");return;}
    if(j->command==WAKE){
        if(wake(j)==0){
            /* Wake-on-LAN has no acknowledgement, use the sent activity policy. */
            puts("[+] PowerOn: magic packets submitted (power state not verified)");
        } else reply(j,false,"Wake-on-LAN send failed");
    } else {
        int r=start_suspend(j);
        if(r)reply(j,false,r==-2?"SSH identity or host pin unavailable; check setup and permissions":r==-3?"SSH fork failed":"Invalid SSH data directory");
    }
}
int main(int argc,char **argv){
    const char *path=argc>1?argv[1]:getenv("HARMONY_SOCKET");
    if(!path||!*path)path="/tmp/plugins/" ID ".sock";
    if(strlen(path)>=sizeof(((struct sockaddr_un*)0)->sun_path))return 1;
    setvbuf(stdout,NULL,_IOLBF,0);umask(0077);
    struct sigaction sa={.sa_handler=stop};sigemptyset(&sa.sa_mask);
    sigaction(SIGTERM,&sa,NULL);sigaction(SIGINT,&sa,NULL);signal(SIGPIPE,SIG_IGN);
    ipc=socket(AF_UNIX,SOCK_DGRAM,0);if(ipc<0)return 1;
    struct sockaddr_un a={.sun_family=AF_UNIX};strcpy(a.sun_path,path);
    unlink(path);if(bind(ipc,(struct sockaddr*)&a,sizeof(a))<0){perror("bind");close(ipc);return 1;}
    bool handled=false;
    const char *d=getenv("HARMONY_ON_DEMAND");
    bool on_demand=d&&!strcmp(d,"1");
    puts("[*] " ID " listening");
    while(running){
        child_step();
        if(handled&&on_demand&&!child)break;
        struct pollfd p={.fd=ipc,.events=POLLIN};
        int r=poll(&p,1,child?50:500);
        if(r<0){if(errno==EINTR)continue;break;}
        if(p.revents&(POLLERR|POLLHUP|POLLNVAL))break;
        if(p.revents&POLLIN){
            char raw[MAX_MSG+1];ssize_t n=recv(ipc,raw,MAX_MSG,MSG_DONTWAIT|MSG_TRUNC);
            if(n<=0||n>=MAX_MSG||memchr(raw,0,(size_t)n))continue;
            raw[n]=0;Job j;int parsed=parse(raw,&j);
            if(!parsed)continue;
            handled=true;
            if(parsed<0)reply(&j,false,"invalid command/config (MAC, IPv4, username, SSH host key or port)");
            else dispatch(&j);
        }
    }
    if(child){stop_child();reply(&active,false,"plugin stopping; power state unknown");}
    close(ipc);unlink(path);return 0;
}
