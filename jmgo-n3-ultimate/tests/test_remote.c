/* Test real protocol functions with a loopback fake TV, without the Hub socket. */
#include "../remote_worker.c"
#include <assert.h>
int main(int argc,char **argv){
    s_ctl.fd=s_polo.fd=-1;
    signal(SIGPIPE,SIG_IGN);
    if(argc<2)return 2;
    if(!strcmp(argv[1],"init"))return prepare_identity()!=0;
    if(!strcmp(argv[1],"fuzz")){
        uint32_t state=0x9a73f17bu;
        unsigned char buf[256];
        for(unsigned i=0;i<250000;i++){
            size_t n=i%sizeof(buf);
            for(size_t k=0;k<n;k++){state^=state<<13;state^=state>>17;state^=state<<5;buf[k]=(unsigned char)state;}
            const unsigned char *p=buf,*data;int field,wire;uint64_t val;
            while(p<buf+n){
                const unsigned char *next=read_field(p,buf+n,&field,&wire,&val,&data);
                if(!next)break;
                assert(next>p&&next<=buf+n);p=next;
            }
            (void)parse_remote_start(buf,n);
            (void)is_polo_status_ok(buf,n);
        }
        puts("PASS 250000 deterministic parser inputs");return 0;
    }
    if(!strcmp(argv[1],"unit")){
        unsigned char packet[256];
        const char *a=jmgo_hdmi_uri(1),*b=jmgo_hdmi_uri(2);
        assert(a&&b&&!strcmp(a,"content://android.media.tv/passthrough/com.mediatek.tis%2F.HdmiInputService%2FHW2"));
        assert(!strcmp(b,"content://android.media.tv/passthrough/com.mediatek.tis%2F.HdmiInputService%2FHW3"));
        assert(!jmgo_hdmi_uri(3));
        size_t n=build_remote_app_link(packet,sizeof(packet),a);
        assert(n==strlen(a)+5&&packet[0]==0xd2&&packet[1]==5&&packet[3]==0x0a&&packet[4]==strlen(a)&&!memcmp(packet+5,a,strlen(a)));
        assert(is_polo_status_ok((unsigned char[]){8,2,16,200,1},5));
        assert(!is_polo_status_ok((unsigned char[]){8,2,16,0x90,3},5));
        puts("PASS HDMI1/2 protobuf and POLO status");return 0;
    }
    if(prepare_identity())return 1;
    RemoteRequest r={0};snprintf(r.host,sizeof(r.host),"127.0.0.1");
    if(!strcmp(argv[1],"pair")){
        r.kind=R_PAIR_START;remote_run(&r);if(!s_polo.active)return 1;
        if(!fgets(r.pin,sizeof(r.pin),stdin)||strlen(r.pin)!=6)return 1;
        r.kind=R_PAIR_PIN;remote_run(&r);return !has_pin(r.host);
    }
    if(!strcmp(argv[1],"worker-control")){
        int f[2];assert(!socketpair(AF_UNIX,SOCK_SEQPACKET,0,f));pid_t owner=getpid(),pid=fork();assert(pid>=0);
        if(!pid){close(f[0]);jmgo_remote_worker(f[1],-1,-1,owner);}
        close(f[1]);int ok=1;RemoteResult ready;
        assert(recv(f[0],&ready,sizeof(ready),0)==sizeof(ready)&&ready.status==REMOTE_OK);
        for(int i=2;i<argc;i++){
            r.kind=atoi(argv[i])==1?R_HDMI1:R_HDMI2;r.deadline=mono_ms()+6000;
            assert(send(f[0],&r,sizeof(r),0)==sizeof(r));RemoteResult result;
            if(recv(f[0],&result,sizeof(result),0)!=sizeof(result)||result.status!=REMOTE_OK){ok=0;break;}
        }
        close(f[0]);waitpid(pid,NULL,0);return !ok;
    }
    if(!strcmp(argv[1],"control")){
        for(int i=2;i<argc;i++){
            r.kind=atoi(argv[i])==1?R_HDMI1:R_HDMI2;r.deadline=mono_ms()+6000;
            if(remote_run(&r))return 1;
        }
        ctl_disconnect("test done");return 0;
    }
    return 2;
}
