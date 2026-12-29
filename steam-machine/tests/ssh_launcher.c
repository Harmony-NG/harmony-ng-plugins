/* Exercise the actual plugin's SSH launcher without a Harmony Unix socket.
 * The test server's forced command is a harmless echo, never real suspend. */
#define main daemon_main
#include "../steam_machine.c"
#undef main
int main(int argc,char **argv){
    if(argc!=4)return 2;
    Job j={.command=SUSPEND};
    if(!copy(j.host,sizeof(j.host),"127.0.0.1")||
       !copy(j.host_key,sizeof(j.host_key),argv[1])||!host_key_valid(j.host_key)||
       !copy(j.user,sizeof(j.user),argv[3])||!username(j.user))return 2;
    j.port=(unsigned)strtoul(argv[2],NULL,10);
    if(!j.port||j.port>65535)return 2;
    if(start_suspend(&j))return 3;
    while(child){
        child_step();
        if(child){struct timespec d={.tv_nsec=10000000};nanosleep(&d,NULL);}
    }
    return 0;
}
