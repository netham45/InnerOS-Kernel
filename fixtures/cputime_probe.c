/* Diagnostic: 1 s pure spin, CPU clocks vs wall with and without an armed ITIMER_VIRTUAL (artifacts/cputime-timers/probe-armed-vs-unarmed.txt). */
#define _GNU_SOURCE
#include <stdio.h>
#include <time.h>
#include <sys/time.h>
#include <sys/resource.h>
#include <signal.h>
#include <stdlib.h>
static double now(clockid_t c){struct timespec t;clock_gettime(c,&t);return t.tv_sec+t.tv_nsec/1e9;}
static void run(const char*n,int arm){
  struct rusage a,b; double w0,c0,p0; volatile unsigned long x=0; unsigned long i;
  signal(SIGVTALRM,SIG_IGN);
  if(arm){struct itimerval it={{0,0},{3600,0}};setitimer(ITIMER_VIRTUAL,&it,0);}
  getrusage(RUSAGE_SELF,&a); w0=now(CLOCK_MONOTONIC); c0=now(CLOCK_THREAD_CPUTIME_ID); p0=now(CLOCK_PROCESS_CPUTIME_ID);
  do{for(i=0;i<20000;i++)x++;}while(now(CLOCK_MONOTONIC)-w0<1.0);
  double w=now(CLOCK_MONOTONIC)-w0,c=now(CLOCK_THREAD_CPUTIME_ID)-c0,p=now(CLOCK_PROCESS_CPUTIME_ID)-p0; getrusage(RUSAGE_SELF,&b);
  printf("%-8s wall %.3f thread %.3f process %.3f utime %.3f stime %.3f\n",n,w,c,p,(b.ru_utime.tv_sec-a.ru_utime.tv_sec)+(b.ru_utime.tv_usec-a.ru_utime.tv_usec)/1e6,(b.ru_stime.tv_sec-a.ru_stime.tv_sec)+(b.ru_stime.tv_usec-a.ru_stime.tv_usec)/1e6);
  if(arm){struct itimerval z={{0,0},{0,0}};setitimer(ITIMER_VIRTUAL,&z,0);}
}
int main(){run("unarmed",0);run("armed",1);run("unarmed",0);run("armed",1);return 0;}
