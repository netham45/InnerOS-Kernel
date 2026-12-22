#define _POSIX_C_SOURCE 200809L
#include "fwcache.h"
#include "ps5_fw_ids.h"
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

const char *const fwcache_phase_names[FWCACHE_PHASE_COUNT] = {
    "read_only", "loader_install", "iface_safe", "core_ladder"
};
struct fwcache {
    char *path, *key, *identity, *resolution, *values, *tests, *results, *report;
    char state[80];
    size_t count, next;
    int active;
};
static char *copy(const char *s) { size_t n=strlen(s)+1;char *p=malloc(n);if(p)memcpy(p,s,n);return p; }
static int key_ok(const char *key){if(strlen(key)!=64)return 0;for(const char *p=key;*p;p++)if((*p<'0'||*p>'9')&&(*p<'a'||*p>'f'))return 0;return 1;}
/* Accept the complete JSON value, honoring quoted strings and nesting. The
 * cache always writes its own outer envelope, not arbitrary input JSON. */
static const char *end_value(const char *p) {
    if(!p)return NULL;
    while(*p==' '||*p=='\n'||*p=='\t'||*p=='\r')p++;
    if(*p=='"'){int esc=0;for(p++;*p;p++){if(esc){esc=0;continue;}if(*p=='\\'){esc=1;continue;}if(*p=='"')return p+1;}return NULL;}
    if(*p=='['||*p=='{'){char stack[128];int n=0,quoted=0,esc=0;
        for(;*p;p++){if(quoted){if(esc)esc=0;else if(*p=='\\')esc=1;else if(*p=='"')quoted=0;continue;}
            if(*p=='"'){quoted=1;continue;}if(*p=='['||*p=='{'){if(n==128)return NULL;stack[n++]=*p;}
            else if(*p==']'||*p=='}'){if(!n||stack[--n]!=(*p==']'?'[':'{'))return NULL;if(!n)return p+1;}}
        return NULL;
    }
    const char *s=p;while(*p&&*p!=','&&*p!=']'&&*p!='}'&&*p!='\n')p++;return p==s?NULL:p;
}
static char *slice(const char *a,const char *b){if(!a||!b||b<a)return NULL;size_t n=(size_t)(b-a);char *s=malloc(n+1);if(s){memcpy(s,a,n);s[n]=0;}return s;}
static char *field(const char *json,const char *name){
    if(!json||*json!='{')return NULL;
    const char *p=json+1;size_t n=strlen(name);
    while(*p){while(*p==' '||*p=='\n'||*p==',')p++;if(*p=='}')break;
        if(*p!='"')return NULL;const char *k=p+1,*key_end=end_value(p);if(!key_end)return NULL;p=key_end;
        while(*p==' '||*p=='\n')p++;if(*p++!=':')return NULL;
        while(*p==' '||*p=='\n')p++;const char *e=end_value(p);if(!e)return NULL;
        if((size_t)(key_end-k-1)==n&&!memcmp(k,name,n))return slice(p,e);
        p=e;
    }
    return NULL;
}
static char *unquote(const char *s){size_t n=strlen(s);return n>=2&&s[0]=='"'&&s[n-1]=='"'?slice(s+1,s+n-1):NULL;}
static char *escape(const char *s){size_t len=strlen(s),n=0;char *r=malloc(len*6+3);if(!r)return NULL;r[n++]='"';for(size_t i=0;i<len;i++){unsigned char ch=(unsigned char)s[i];if(ch=='"'||ch=='\\'){r[n++]='\\';r[n++]=(char)ch;}else if(ch<32){static const char h[]="0123456789abcdef";r[n++]='\\';r[n++]='u';r[n++]='0';r[n++]='0';r[n++]=h[ch>>4];r[n++]=h[ch&15];}else r[n++]=(char)ch;}r[n++]='"';r[n]=0;return r;}
typedef struct { char *s; size_t n, cap; } Text;
static int append(Text *t,const char *s){
    size_t len=strlen(s);
    if(len>SIZE_MAX-t->n-1)return -1;
    size_t need=t->n+len+1;
    if(need>t->cap){size_t cap=t->cap?t->cap:256;
        while(cap<need){if(cap>SIZE_MAX/2)return -1;cap*=2;}
        char *next=realloc(t->s,cap);if(!next)return -1;t->s=next;t->cap=cap;
    }
    memcpy(t->s+t->n,s,len+1);t->n+=len;return 0;
}
static int append_json_string(Text *t,const char *s){
    char *quoted=escape(s);if(!quoted)return -1;
    int result=append(t,quoted);free(quoted);return result;
}
static size_t test_count(const char *s){
    if(!s||*s!='['||!end_value(s))return (size_t)-1;
    size_t n=0;int previous=-1;const char *p=s+1;
    while(*p){while(*p==' '||*p=='\n'||*p==',')p++;
        if(*p==']')return n;if(*p!='{')return (size_t)-1;
        const char *end=end_value(p);if(!end)return (size_t)-1;
        char *item=slice(p,end);if(!item)return (size_t)-1;
        char *raw=field(item,"phase"),*phase=raw?unquote(raw):NULL;
        char *name=field(item,"name"),*ids=field(item,"ids"),*recipes=field(item,"recipes");
        int group=-1;for(int i=0;i<FWCACHE_PHASE_COUNT;i++)if(phase&&!strcmp(phase,fwcache_phase_names[i]))group=i;
        int valid=group>=previous&&group>=0&&name&&*name=='"'&&ids&&*ids=='['&&recipes&&*recipes=='{';
        free(item);free(raw);free(phase);free(name);free(ids);free(recipes);
        if(!valid)return (size_t)-1;previous=group;n++;p=end;
    }
    return (size_t)-1;
}
static int atomic_write(const char *path,const char *data,size_t len){
    size_t plen=strlen(path);char *tmp=malloc(plen+16);if(!tmp)return -1;
    sprintf(tmp,"%s.tmp.XXXXXX",path);int fd=mkstemp(tmp);if(fd<0){free(tmp);return -1;}
    size_t pos=0;int ok=1;while(pos<len){ssize_t n=write(fd,data+pos,len-pos);if(n<0&&errno==EINTR)continue;if(n<=0){ok=0;break;}pos+=(size_t)n;}
    if(ok&&fsync(fd))ok=0;if(close(fd))ok=0;
    if(ok&&rename(tmp,path))ok=0;
    if(ok){char *dir=copy(path);if(!dir)ok=0;else {char *slash=strrchr(dir,'/');if(slash){if(slash==dir)slash[1]=0;else *slash=0;}else strcpy(dir,".");int d=open(dir,O_RDONLY|O_DIRECTORY);if(d<0||fsync(d))ok=0;if(d>=0&&close(d))ok=0;free(dir);}}
    if(!ok)unlink(tmp);free(tmp);return ok?0:-1;
}
/* Project the engine's per-ID records into the flat JSON value map consumed
 * by the loader. Failed/unresolved records are deliberately absent. */
static char *resolved_values(const char *report){
    char *ids=field(report,"ids");if(!ids)return copy("{}");
    size_t cap=strlen(ids)+3,at=0;char *out=malloc(cap);
    if(!out){free(ids);return NULL;}out[at++]='{';
    const char *p=ids+1;
    for(;;){while(*p==' '||*p=='\n'||*p==',')p++;
        if(*p=='}')break;if(*p!='"')goto bad;
        const char *key=p,*key_end=end_value(p);if(!key_end)goto bad;p=key_end;
        while(*p==' ')p++;if(*p++!=':')goto bad;
        while(*p==' ')p++;const char *end=end_value(p);if(!end)goto bad;
        char *item=slice(p,end),*status=item?field(item,"status"):NULL;
        char *value=item?field(item,"value"):NULL;
        if(!item||!status||!value){free(item);free(status);free(value);goto bad;}
        if(!strcmp(status,"\"resolved\"")){
            if(at>1)out[at++]=',';
            size_t kn=(size_t)(key_end-key),vn=strlen(value);
            if(at+kn+vn+3>cap){free(item);free(status);free(value);goto bad;}
            memcpy(out+at,key,kn);at+=kn;out[at++]=':';
            memcpy(out+at,value,vn);at+=vn;
        }
        free(item);free(status);free(value);p=end;
    }
    out[at++]='}';out[at]=0;free(ids);return out;
bad:free(ids);free(out);return NULL;
}
static int persist(fwcache *c){
    char *key=escape(c->key),*state=escape(c->state),*report=escape(c->report?c->report:"");if(!key||!state||!report){free(key);free(state);free(report);return -1;}
    size_t cap=strlen(c->identity)+strlen(c->resolution)+strlen(c->values)+strlen(c->tests)+strlen(c->results)+strlen(key)+strlen(state)+strlen(report)+320;
    char *buf=malloc(cap);if(!buf){free(key);free(state);free(report);return -1;}
    int n=snprintf(buf,cap,"{\"schema\":1,\"key\":%s,\"identity\":%s,\"state\":%s,\"values\":%s,\"resolution\":%s,\"test_order\":%s,\"results\":%s,\"next\":%zu,\"active\":%d,\"report\":%s}\n",key,c->identity,state,c->values,c->resolution,c->tests,c->results,c->next,c->active,report);
    int ret=n<0||(size_t)n>=cap?-1:atomic_write(c->path,buf,(size_t)n);
    free(key);free(state);free(report);free(buf);return ret;
}
void fwcache_close(fwcache *c){if(!c)return;free(c->path);free(c->key);free(c->identity);free(c->resolution);free(c->values);free(c->tests);free(c->results);free(c->report);free(c);}
static int valid_json(const char *p){if(!p)return 0;const char *e=end_value(p);if(!e)return 0;while(*e==' '||*e=='\n'||*e=='\r')e++;return *e==0;}
fwcache *fwcache_open(const char *path,const char *key,const char *identity,const char *resolution,const char *tests){
    if(!path||!key||!key_ok(key)||!identity||!resolution||!tests||!valid_json(identity)||!valid_json(resolution)||!valid_json(tests))return NULL;
    fwcache *c=calloc(1,sizeof(*c));if(!c)return NULL;c->path=copy(path);c->key=copy(key);c->active=-1;if(!c->path||!c->key)goto bad;
    int fd=open(path,O_RDONLY);if(fd<0&&errno!=ENOENT)goto bad;
    if(fd>=0){struct stat st;if(fstat(fd,&st)||st.st_size<0||st.st_size>32*1024*1024){close(fd);goto bad;}
        char *buf=malloc((size_t)st.st_size+1);if(!buf){close(fd);goto bad;}size_t at=0;while(at<(size_t)st.st_size){ssize_t n=read(fd,buf+at,(size_t)st.st_size-at);if(n<0&&errno==EINTR)continue;if(n<=0){free(buf);close(fd);goto bad;}at+=(size_t)n;}close(fd);buf[at]=0;
        char *k=field(buf,"key"),*s=field(buf,"state"),*a=field(buf,"active"),*next=field(buf,"next"),*r=field(buf,"report");
        c->identity=field(buf,"identity");c->resolution=field(buf,"resolution");c->values=field(buf,"values");c->tests=field(buf,"test_order");c->results=field(buf,"results");
        char *actual=k?unquote(k):NULL,*state=s?unquote(s):NULL;c->report=r?unquote(r):NULL;
        int ok=actual&&state&&a&&next&&c->report&&c->identity&&c->resolution&&c->values&&c->tests&&c->results&&!strcmp(actual,key)&&!strcmp(c->identity,identity)&&(!strcmp(c->tests,tests)||!strcmp(tests,"[]"))&&valid_json(c->resolution);
        if(ok){char *end;c->next=strtoull(next,&end,10);ok=!*end;c->active=(int)strtol(a,&end,10);ok=ok&&!*end&&strlen(state)<sizeof(c->state);if(ok)strcpy(c->state,state);}
        free(k);free(s);free(a);free(next);free(r);free(actual);free(state);free(buf);if(!ok)goto bad;
        c->count=test_count(c->tests);if(c->count==(size_t)-1||c->next>c->count||c->active>=(int)c->count)goto bad;
        if(!strcmp(c->state,"verifying")&&c->active>=0){snprintf(c->state,sizeof(c->state),"failed:verify %d",c->active);free(c->report);char msg[128];snprintf(msg,sizeof(msg),"unfinished test %d; inspect test_order and synced results",c->active);c->report=copy(msg);if(!c->report||persist(c))goto bad;}
    }else{c->identity=copy(identity);c->resolution=copy(resolution);c->values=resolved_values(resolution);c->tests=copy(tests);c->results=copy("[]");c->report=copy("");c->count=test_count(tests);strcpy(c->state,"discovering");if(c->count==(size_t)-1||!c->identity||!c->resolution||!c->values||!c->tests||!c->results||!c->report||persist(c))goto bad;}
    if(!c->path||!c->key)goto bad;return c;
bad:fwcache_close(c);return NULL;
}
int fwcache_resolution(fwcache *c,const char *json){if(!c||strcmp(c->state,"discovering")||!valid_json(json))return -1;char *value=copy(json),*values=resolved_values(json);if(!value||!values){free(value);free(values);return -1;}free(c->resolution);free(c->values);c->resolution=value;c->values=values;return persist(c);}
int fwcache_order(fwcache *c,const char *json){if(!c||strcmp(c->tests,"[]")||c->next||c->active!=-1||(strcmp(c->state,"discovering")&&strcmp(c->state,"discovered"))||!valid_json(json))return -1;size_t count=test_count(json);if(count==(size_t)-1||!count)return -1;char *value=copy(json);if(!value)return -1;free(c->tests);c->tests=value;c->count=count;return persist(c);}
int fwcache_discovered(fwcache *c,int go,const char *detail){if(!c||strcmp(c->state,"discovering"))return -1;strcpy(c->state,go?"discovered":"failed:discovery");free(c->report);c->report=copy(detail?detail:"");return c->report?persist(c):-1;}
int fwcache_begin(fwcache *c,size_t i){if(!c||i!=c->next||i>=c->count||c->active!=-1||(strcmp(c->state,"discovered")&&strcmp(c->state,"verifying")))return -1;strcpy(c->state,"verifying");c->active=(int)i;return persist(c);}
static int complete(fwcache *c,size_t i,int success,const char *detail,const char *failure_state){
    if(!c||strcmp(c->state,"verifying")||c->active!=(int)i)return -1;
    char *d=escape(detail?detail:"");if(!d)return -1;size_t cap=strlen(c->results)+strlen(d)+100;char *r=malloc(cap);if(!r){free(d);return -1;}size_t old=strlen(c->results);if(!old||c->results[old-1]!=']'){free(d);free(r);return -1;}
    snprintf(r,cap,"%.*s%s{\"test\":%zu,\"result\":\"%s\",\"detail\":%s}]",(int)(old-1),c->results,c->next?",":"",i,success?"success":"fail",d);
    free(d);free(c->results);c->results=r;c->active=-1;c->next++;
    if(!success){if(failure_state)snprintf(c->state,sizeof(c->state),"%s",failure_state);
        else snprintf(c->state,sizeof(c->state),"failed:verify %zu",i);
        free(c->report);c->report=copy(detail?detail:"");if(!c->report)return -1;}
    return persist(c);
}
int fwcache_complete(fwcache *c,size_t i,int success,const char *detail){
    return complete(c,i,success,detail,NULL);
}
int fwcache_complete_reference(fwcache *c,size_t i,int success,const char *detail){
    return complete(c,i,success,detail,"failed:verify:reference");
}
int fwcache_verified(fwcache *c){if(!c||strcmp(c->state,"verifying")||c->active!=-1||c->next!=c->count)return -1;strcpy(c->state,"verified");return persist(c);}
const char *fwcache_state(const fwcache *c){return c?c->state:NULL;}
size_t fwcache_next_test(const fwcache *c){return c?c->next:0;}

static int equal_reference_value(const char *want,const char *got){
    if(!got)return 0;
    if(*want=='{'){
        if(*got!='{')return 0;
        static const char *const keys[]={"table","entries","thunk","landing"};
        for(size_t i=0;i<4;i++){
            char *left=field(want,keys[i]),*right=field(got,keys[i]);
            int equal=left&&right&&!strcmp(left,right);
            free(left);free(right);if(!equal)return 0;
        }
        return 1;
    }
    if(*want>='0'&&*want<='9'&&got[0]=='"'&&got[1]=='0'&&got[2]=='x'){
        char *end;unsigned long long v=strtoull(want,&end,10);
        if(*end)return 0;char *stop;unsigned long long g=strtoull(got+1,&stop,16);
        return stop!=got+1&&*stop=='"'&&g==v;
    }
    return !strcmp(want,got);
}
/* A firmware may lack an optional ID: its feature is off there, which is not a mismatch with the reference. */
static int optional_id(const char *id){
#define OPTIONAL_NAME(name,text) text,
    static const char *const ids[]={PS5_FW_OPTIONAL_IDS(OPTIONAL_NAME) NULL};
#undef OPTIONAL_NAME
    for(size_t i=0;ids[i];i++)if(!strcmp(ids[i],id))return 1;
    return 0;
}
int fwcache_reference_compare(const fwcache *c,const struct fw_reference *ref,char **report){
    if(!c||!ref||!report)return -1;
    *report=NULL;Text differences={0},summary={0};size_t equal=0;
    for(size_t i=0;i<ref->count;i++){
        const struct fw_ref_value *row=&ref->values[i];
        char *actual=field(c->values,row->id);
        if(equal_reference_value(row->json,actual)||(!actual&&optional_id(row->id)))equal++;
        else if(append(&differences,row->id)||append(&differences," expected=")||
                append(&differences,row->json)||append(&differences," discovered=")||
                append(&differences,actual?actual:"<missing>")||append(&differences,"\n")){
            free(actual);goto bad;
        }
        free(actual);
    }
    char heading[128];snprintf(heading,sizeof(heading),"reference %s: %zu/%zu equal",ref->name,equal,ref->count);
    if(append(&summary,heading)||(equal!=ref->count&&
       (append(&summary,"\n")||append(&summary,differences.s?differences.s:""))))goto bad;
    free(differences.s);*report=summary.s;return equal==ref->count?0:1;
bad:free(differences.s);free(summary.s);return -1;
}
char *fwcache_reference_order(const fwcache *c,const struct fw_reference *ref){
    if(!c||!ref)return NULL;
    char *ids=field(c->resolution,"ids");Text result={0},label={0};
    if(!ids||append(&label,"reference ")||append(&label,ref->name)||
       append(&result,"[{\"phase\":\"read_only\",\"name\":")||
       append_json_string(&result,label.s)||append(&result,",\"ids\":["))goto bad;
    for(size_t i=0;i<ref->count;i++){
        if((i&&append(&result,","))||append_json_string(&result,ref->values[i].id))goto bad;
    }
    if(append(&result,"],\"recipes\":{"))goto bad;
    for(size_t i=0;i<ref->count;i++){
        const char *id=ref->values[i].id;char *row=field(ids,id);
        char *lists=row?field(row,"lists"):NULL;
        if(!lists||*lists!='['){free(row);free(lists);goto bad;}
        if((i&&append(&result,","))||append_json_string(&result,id)||append(&result,":[")){
            free(row);free(lists);goto bad;
        }
        int matched=0;const char *p=lists+1;
        for(;;){
            while(*p==' '||*p=='\n'||*p==',')p++;
            if(*p==']')break;
            const char *end=end_value(p);char *item=end?slice(p,end):NULL;
            char *status=item?field(item,"status"):NULL,*which=item?field(item,"which"):NULL;
            if(!item||!status||!which){free(item);free(status);free(which);free(row);free(lists);goto bad;}
            if(!strcmp(status,"\"match\"")){
                if((matched&&append(&result,","))||append(&result,which)){
                    free(item);free(status);free(which);free(row);free(lists);goto bad;
                }
                matched++;
            }
            free(item);free(status);free(which);p=end;
        }
        free(row);free(lists);
        if((!matched&&!optional_id(id))||append(&result,"]"))goto bad;
    }
    if(append(&result,"}}]"))goto bad;
    free(label.s);free(ids);return result.s;
bad:free(label.s);free(ids);free(result.s);return NULL;
}
char *fwcache_discovery_report(const fwcache *c){
    if(!c)return NULL;char *ids=field(c->resolution,"ids");Text report={0};
    if(!ids||*ids!='{'){free(ids);return copy("discovery report unavailable");}
    const char *p=ids+1;int failures=0;
    while(*p){
        while(*p==' '||*p=='\n'||*p==',')p++;
        if(*p=='}')break;
        if(*p!='"')goto bad;const char *end=end_value(p);
        char *id=end?slice(p+1,end-1):NULL;
        if(!id){goto bad;}p=end;
        while(*p==' ')p++;if(*p++!=':'){free(id);goto bad;}
        while(*p==' ')p++;end=end_value(p);
        char *item=end?slice(p,end):NULL,*status=item?field(item,"status"):NULL;
        char *reason=item?field(item,"reason"):NULL;
        if(!item||!status){free(id);free(item);free(status);free(reason);goto bad;}
        if(strcmp(status,"\"resolved\"")){
            if(append(&report,id)||append(&report,": ")||
               append(&report,reason?reason:"unresolved")||append(&report,"\n")){
                free(id);free(item);free(status);free(reason);goto bad;
            }
            failures++;
        }
        free(id);free(item);free(status);free(reason);p=end;
    }
    free(ids);if(!failures&&append(&report,"discovery failed without unresolved IDs"))goto bad_report;
    return report.s;
bad:free(ids);
bad_report:free(report.s);return NULL;
}
