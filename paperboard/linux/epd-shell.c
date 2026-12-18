// Small PTY relay: serial keyboard/output plus a copy to the Paperboard text device.
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <termios.h>
#include <unistd.h>
static struct termios saved;
static int raw;
static volatile sig_atomic_t stopped;
static void restore(void){if(raw)tcsetattr(STDIN_FILENO,TCSANOW,&saved);}
static void stop(int sig){stopped=sig;}
static int write_all(int fd,const void* data,size_t len) {
    const char* p=data;
    while(len) {
        ssize_t n=write(fd,p,len);
        if(n<0&&errno==EINTR&&!stopped)continue;
        if(n<=0)return -1;
        p+=n;len-=n;
    }
    return 0;
}
// The serial side is the ESP32-S3 USB-Serial-JTAG: it only drains while a USB host reads it. On
// battery nothing reads it, so never block on it; drop what does not fit. The panel comes first.
static void write_serial(const char* p,size_t len) {
    while(len) {
        ssize_t n=write(STDOUT_FILENO,p,len);
        if(n<0&&errno==EINTR&&!stopped)continue;
        if(n<=0)return;
        p+=n;len-=(size_t)n;
    }
}
// Keys on their way to the shell. The PTY takes no more when the program in front does not read its
// input (or the kernel is short of memory). Never wait for it: the relay would stop, and with it the
// panel, the keyboard and the USB console.
static char keys[4096];
static size_t keys_len;
static int send_keys(int master) {
    while(keys_len) {
        ssize_t n=write(master,keys,keys_len);
        if(n<0&&errno==EINTR&&!stopped)continue;
        if(n==0||(n<0&&(errno==EAGAIN||errno==ENOMEM)))return 0;    // the rest later
        if(n<0)return -1;
        keys_len-=(size_t)n;memmove(keys,keys+n,keys_len);
    }
    return 0;
}
int main(int argc,char** argv) {
    int master,display,status=0;
    char slave[128];
    pid_t child;
    struct winsize size={.ws_row=27,.ws_col=77,.ws_xpixel=539,.ws_ypixel=432};
    // Read-write: the on-screen keyboard sends its keys back through /dev/epd.
    display=open("/dev/epd",O_RDWR|O_CLOEXEC);
    if(display<0)display=open("/dev/epd",O_WRONLY|O_CLOEXEC);
    if(display<0){perror("/dev/epd (Paperboard kernel/firmware required)");return 1;}
    master=posix_openpt(O_RDWR|O_NOCTTY|O_CLOEXEC);
    if(master<0||grantpt(master)||unlockpt(master)||ptsname_r(master,slave,sizeof(slave))) {
        perror("allocate PTY");return 1;
    }
    if(ioctl(master,TIOCSWINSZ,&size)){perror("PTY size");return 1;}
    // Only the documented basic ANSI subset is available; avoid advertising xterm.
    setenv("TERM","vt100",1);setenv("COLUMNS","77",1);setenv("LINES","27",1);
    if(tcgetattr(STDIN_FILENO,&saved)==0) {
        struct termios t=saved;cfmakeraw(&t);
        if(tcsetattr(STDIN_FILENO,TCSANOW,&t)){perror("serial raw mode");return 1;}
        raw=1;atexit(restore);
    }
    struct sigaction action={.sa_handler=stop};sigemptyset(&action.sa_mask);
    sigaction(SIGTERM,&action,NULL);sigaction(SIGHUP,&action,NULL);sigaction(SIGINT,&action,NULL);
    signal(SIGPIPE,SIG_IGN);
    // vfork is supported by NOMMU Linux. Child only prepares descriptors and execs.
    child=vfork();
    if(child==0) {
        if(setsid()<0)_exit(126);
        int fd=open(slave,O_RDWR);
        if(fd<0)_exit(126);
        if(ioctl(fd,TIOCSCTTY,0)<0)_exit(126);
        if(dup2(fd,0)<0||dup2(fd,1)<0||dup2(fd,2)<0)_exit(126);
        if(fd>2)close(fd);
        if(argc>1)execvp(argv[1],argv+1);
        else execl("/bin/sh","sh","-i",(char*)NULL);
        _exit(127);
    }
    if(child<0){perror("vfork");return 1;}
    fcntl(STDOUT_FILENO,F_SETFL,fcntl(STDOUT_FILENO,F_GETFL)|O_NONBLOCK);
    fcntl(master,F_SETFL,fcntl(master,F_GETFL)|O_NONBLOCK);
    if(write_all(display,"\033[2J\033[H",7))perror("clear display");
    struct pollfd fds[3]={{STDIN_FILENO,POLLIN,0},{master,POLLIN,0},{display,POLLIN,0}};
    while(!stopped) {
        char buf[512];
        // While keys wait, leave further serial input in its driver (the USB host then waits: a file
        // push loses nothing) and try again when the PTY has room, at the latest in 100 ms.
        fds[0].fd=keys_len?-1:STDIN_FILENO;
        fds[1].events=(short)(POLLIN|(keys_len?POLLOUT:0));
        int ret=poll(fds,3,keys_len?100:-1);
        if(ret<0){if(errno==EINTR)continue;perror("poll");break;}
        if(fds[1].revents&(POLLIN|POLLHUP|POLLERR)) {
            ssize_t n=read(master,buf,sizeof(buf));
            if(n==0||(n<0&&errno!=EINTR&&errno!=EAGAIN))break;
            // A failed panel write (no memory, firmware busy) loses this text, not the whole shell.
            if(n>0){if(write_all(display,buf,(size_t)n)){}write_serial(buf,(size_t)n);}
        }
        if(fds[0].revents&(POLLIN|POLLHUP|POLLERR)) {
            ssize_t n=read(STDIN_FILENO,keys,sizeof(buf));   // keys[] is empty here
            if(n==0||(n<0&&errno!=EINTR&&errno!=EAGAIN))break;
            if(n>0)keys_len=(size_t)n;
        }
        if(fds[2].revents&POLLIN) {   // on-screen keyboard keys
            // One read = one packet from core 0. A packet starting "ESC P pb:" is a report (pbmem),
            // not typing: it goes to /tmp/pbmem.txt so it can be read over USB or ssh.
            static char rx[2048];
            ssize_t n=read(display,rx,sizeof(rx));
            if(n>=5 && !memcmp(rx,"\033Ppb:",5)) {
                int f=open("/tmp/pbmem.txt",O_WRONLY|O_CREAT|O_TRUNC|O_CLOEXEC,0644);
                if(f>=0){if(write_all(f,rx+5,(size_t)n-5)){}close(f);}
            }
            else if(n>0){if((size_t)n<=sizeof(keys)-keys_len){memcpy(keys+keys_len,rx,(size_t)n);keys_len+=(size_t)n;}}
            else if(n<0&&errno!=EINTR&&errno!=EAGAIN)fds[2].fd=-1;   // older kernel: no keyboard input
        } else if(fds[2].revents&(POLLERR|POLLNVAL))fds[2].fd=-1;
        if(send_keys(master))break;
    }
    close(master);close(display);restore();raw=0;
    // Closing the PTY hangs up the child. Also cover programs ignoring SIGHUP.
    kill(child,SIGHUP);
    while(waitpid(child,&status,0)<0)if(errno!=EINTR)return 1;
    return WIFEXITED(status)?WEXITSTATUS(status):128+WTERMSIG(status);
}
