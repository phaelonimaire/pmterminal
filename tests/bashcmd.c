/* Feed a command to an INTERACTIVE bash on a pty and print what comes back.
 * PT_CMD selects the command (default "ls").
 *
 * HARNESS DISCIPLINE (an earlier version leaked processes and left bash spinning
 * at 100% CPU): never do a bare read() on the master -- it blocks forever when
 * the child produces nothing -- and ALWAYS hard-kill the child on every exit
 * path, including an overall deadline. */
#define INCL_DOSPROCESS
#include <os2.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <fcntl.h>
#include <pty.h>
#include <termios.h>
#include <process.h>
#include <sys/select.h>
#include <sys/time.h>
#include <sys/wait.h>

static int gPid = -1;

static void reap(void)
{
    int st;
    if (gPid <= 0) return;
    DosKillProcess(0, gPid);
    { char p[16]; snprintf(p, sizeof p, "%d", gPid);
      spawnl(P_WAIT, "C:/hardkill.exe", "hardkill", "-9", p, (char*)0); }
    waitpid(gPid, &st, WNOHANG);
    gPid = -1;
}

int main(void){
    int m,s,o0,o1,o2,i,n; char name[64],buf[1024],cmd[256];
    const char *c = getenv("PT_CMD"); if(!c) c="ls";
    struct winsize ws; memset(&ws,0,sizeof ws); ws.ws_col=80; ws.ws_row=25;
    putenv("LIBPATHSTRICT=T");putenv("BEGINLIBPATH=C:/ptylib");putenv("TERM=ansi");
    putenv("PS1=bc$ ");putenv("HOME=/@unixroot/root");putenv("PATH=/@unixroot/usr/bin;C:/os2");
    if(openpty(&m,&s,name,NULL,&ws)!=0){puts("openpty fail");return 1;}
    fcntl(m,F_SETFD,FD_CLOEXEC);
    o0=dup(0);o1=dup(1);o2=dup(2);dup2(s,0);dup2(s,1);dup2(s,2);
    gPid=spawnl(P_NOWAIT,"/@unixroot/usr/bin/bash.exe","bash","-i",(char*)0);
    dup2(o0,0);dup2(o1,1);dup2(o2,2);close(o0);close(o1);close(o2);close(s);
    if(gPid<0){printf("spawn failed\n");return 1;}
    printf("spawned bash pid=%d cmd='%s'\n",gPid,c);
    DosSleep(1500);
    snprintf(cmd,sizeof cmd,"%s\n",c); write(m,cmd,strlen(cmd));
    for(i=0;i<12;i++){                      /* bounded: <=12 * 500ms = 6s */
        fd_set rf; struct timeval tv;
        FD_ZERO(&rf); FD_SET(m,&rf); tv.tv_sec=0; tv.tv_usec=500000;
        if(select(m+1,&rf,NULL,NULL,&tv)>0 && FD_ISSET(m,&rf)){
            n=read(m,buf,sizeof buf-1);
            if(n>0){buf[n]=0;printf("[%d] %s\n",i,buf);} else break;
        }
    }
    { int st; printf(waitpid(gPid,&st,WNOHANG)==gPid?"bash EXITED\n":"bash ALIVE\n"); }
    reap();                                  /* unconditional */
    return 0;
}
