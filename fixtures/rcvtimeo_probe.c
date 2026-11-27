#define _GNU_SOURCE
#include <arpa/inet.h>
#include <errno.h>
#include <netinet/in.h>
#include <stdio.h>
#include <sys/socket.h>
#include <time.h>
#include <unistd.h>
static long ms(void){struct timespec t;clock_gettime(CLOCK_MONOTONIC,&t);return t.tv_sec*1000+t.tv_nsec/1000000;}
int main(void){setvbuf(stdout,0,_IONBF,0);
  int l=socket(AF_INET,SOCK_STREAM,0);struct sockaddr_in a={0};a.sin_family=AF_INET;a.sin_addr.s_addr=htonl(INADDR_LOOPBACK);
  bind(l,(void*)&a,sizeof a);listen(l,4);socklen_t n=sizeof a;getsockname(l,(void*)&a,&n);
  int c=socket(AF_INET,SOCK_STREAM,0);connect(c,(void*)&a,sizeof a);int s=accept(l,0,0);
  struct timeval tv={1,0};
  printf("setsockopt RCVTIMEO=%d\n",setsockopt(c,SOL_SOCKET,SO_RCVTIMEO,&tv,sizeof tv));
  struct timeval g={0};socklen_t gl=sizeof g;getsockopt(c,SOL_SOCKET,SO_RCVTIMEO,&g,&gl);printf("get RCVTIMEO=%ld.%06ld\n",(long)g.tv_sec,(long)g.tv_usec);
  char b[8];long t0=ms();ssize_t r=recv(c,b,8,0);printf("recv r=%zd errno=%d after %ld ms (expect -1 EAGAIN ~1000ms)\n",r,errno,ms()-t0);
  return 0;}
