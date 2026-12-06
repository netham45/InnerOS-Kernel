#define _POSIX_C_SOURCE 200809L
#include "fwscan.h"
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>

static int uintarg(const char *s,uint64_t *v){char *end=NULL;errno=0;unsigned long long n=strtoull(s,&end,0);if(errno||!s[0]||*end||s[0]=='-')return 0;*v=(uint64_t)n;return 1;}
static char *readfile(const char *path,size_t *size){FILE *fp=fopen(path,"rb");if(!fp)return NULL;if(fseek(fp,0,SEEK_END)){fclose(fp);return NULL;}long n=ftell(fp);if(n<0||fseek(fp,0,SEEK_SET)){fclose(fp);return NULL;}char *data=malloc((size_t)n+1);if(!data){fclose(fp);return NULL;}if(fread(data,1,(size_t)n,fp)!=(size_t)n){free(data);fclose(fp);return NULL;}fclose(fp);data[n]=0;*size=(size_t)n;return data;}
static int suffix(const char *s,const char *end){size_t n=strlen(s),m=strlen(end);return n>=m&&!strcmp(s+n-m,end);}
int main(int argc,char **argv){const char *image=NULL,*recipes=NULL,*registry=NULL,*out=NULL,*basearg=NULL,*sizearg=NULL,*textarg=NULL,*dataarg=NULL,*sidecar=NULL;for(int i=1;i<argc;i++){if(i+1==argc){fprintf(stderr,"missing argument: %s\n",argv[i]);return 2;}const char *v=argv[++i];if(!strcmp(argv[i-1],"--image"))image=v;else if(!strcmp(argv[i-1],"--base"))basearg=v;else if(!strcmp(argv[i-1],"--size-check"))sizearg=v;else if(!strcmp(argv[i-1],"--text-end"))textarg=v;else if(!strcmp(argv[i-1],"--data-start"))dataarg=v;else if(!strcmp(argv[i-1],"--recipes"))recipes=v;else if(!strcmp(argv[i-1],"--registry"))registry=v;else if(!strcmp(argv[i-1],"--out"))out=v;else if(!strcmp(argv[i-1],"--page-sidecar"))sidecar=v;else if(strcmp(argv[i-1],"--env")){fprintf(stderr,"unknown option: %s\n",argv[i-1]);return 2;}}
    uint64_t base,expected,text,data;if(!image||!basearg||!sizearg||!textarg||!dataarg||!recipes||!out||!uintarg(basearg,&base)||!uintarg(sizearg,&expected)||!uintarg(textarg,&text)||!uintarg(dataarg,&data)){fprintf(stderr,"usage: ps5-fwscan --image PATH --base HEX --size-check N --text-end HEX --data-start HEX --recipes DIR [--registry PATH] [--page-sidecar PATH] [--env firmware=HEX] [--env soc_id=HEX] --out PATH\n");return 2;}
    int fd=open(image,O_RDONLY);if(fd<0){perror(image);return 1;}struct stat st;if(fstat(fd,&st)||st.st_size<=0||(uint64_t)st.st_size!=expected||text>expected||data>expected||text>data){fprintf(stderr,"image size or envelope mismatch\n");close(fd);return 1;}
    size_t size=(size_t)st.st_size;unsigned char *mem=mmap(NULL,size,PROT_READ,MAP_PRIVATE,fd,0);close(fd);if(mem==MAP_FAILED){perror("mmap");return 1;}fwscan *f=fwscan_init(mem,size,base,(size_t)text,(size_t)data);if(!f){fprintf(stderr,"invalid envelope\n");munmap(mem,size);return 1;}unsigned char *pages=NULL;
    if(sidecar){size_t count=(size+4095u)/4096u,prefix=(size_t)text/4096u,bytes=0,offset=0;
        struct stat ps;FILE *fp=fopen(sidecar,"rb");
        pages=calloc(count,1);
        if(!fp||!pages||fstat(fileno(fp),&ps)||ps.st_size<0){fprintf(stderr,"cannot open page sidecar %s\n",sidecar);if(fp)fclose(fp);goto bad;}
        bytes=(size_t)ps.st_size;
        if(text%4096u==0&&bytes==count-prefix){memset(pages,1,prefix);offset=prefix;}
        else if(bytes!=count){fprintf(stderr,"page sidecar size mismatch: %s\n",sidecar);fclose(fp);goto bad;}
        int read_ok=fread(pages+offset,1,bytes,fp)==bytes;
        int close_ok=fclose(fp)==0;
        if(!read_ok||!close_ok||fwscan_pages(f,pages,count,4096u)){
            fprintf(stderr,"invalid page sidecar %s: %s\n",sidecar,fwscan_error(f));goto bad;}
    }
    for(int i=1;i+1<argc;i+=2)if(!strcmp(argv[i],"--env")){const char *arg=argv[i+1],*equal=strchr(arg,'=');char key[32];uint64_t value;size_t n=equal?(size_t)(equal-arg):0;if(!n||n>=sizeof(key)||!uintarg(equal+1,&value)){fprintf(stderr,"invalid --env %s\n",arg);goto bad;}memcpy(key,arg,n);key[n]=0;if(fwscan_env(f,key,value)){fprintf(stderr,"invalid --env %s: %s\n",arg,fwscan_error(f));goto bad;}}
    DIR *dir=opendir(recipes);if(!dir){perror(recipes);goto bad;}struct dirent *ent;int count=0;while((ent=readdir(dir))){if(!suffix(ent->d_name,".json"))continue;size_t pathlen=strlen(recipes)+strlen(ent->d_name)+2;char *path=malloc(pathlen);if(!path){closedir(dir);goto bad;}snprintf(path,pathlen,"%s/%s",recipes,ent->d_name);size_t n;char *json=readfile(path,&n);if(!json||fwscan_load(f,json,n)){fprintf(stderr,"recipe %s: %s\n",path,fwscan_error(f));free(json);free(path);closedir(dir);goto bad;}count++;free(json);free(path);}closedir(dir);if(!count){fprintf(stderr,"empty recipes directory\n");goto bad;}
    if(registry){size_t n;char *json=readfile(registry,&n);if(!json||fwscan_registry(f,json,n)){fprintf(stderr,"registry %s: %s\n",registry,fwscan_error(f));free(json);goto bad;}free(json);}
    if(fwscan_resolve(f)){fprintf(stderr,"resolution: %s\n",fwscan_error(f));goto bad;}char hash[65];fwscan_sha256(mem,size,hash);char *result=fwscan_emit(f,hash);if(!result)goto bad;FILE *fp=fopen(out,"wb");if(!fp){perror(out);free(result);goto bad;}size_t len=strlen(result);int written=fwrite(result,1,len,fp)==len&&fputc('\n',fp)!=EOF;int closed=fclose(fp)==0;free(result);if(!written||!closed){fprintf(stderr,"cannot write %s\n",out);goto bad;}fwscan_free(f);free(pages);munmap(mem,size);return 0;
bad:fwscan_free(f);free(pages);munmap(mem,size);return 1;}
