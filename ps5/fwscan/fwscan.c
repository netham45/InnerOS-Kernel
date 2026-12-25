#include "fwscan.h"
#include "../fw/table/cfi_gated_landing.h"
#include <ctype.h>
#include <inttypes.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* A compact, strict JSON tree. Nodes refer to one independently owned document. */
typedef struct { char *s; int child, next, type; } J;
typedef struct { J *v; int n, cap; const char *p, *end; int bad; } Doc;
enum { JOBJ=1, JARR, JSTR, JNUM, JBOOL, JNULL };
static void ws(Doc *d) { while (d->p<d->end && (*d->p==' ' || *d->p=='\n' || *d->p=='\r' || *d->p=='\t')) d->p++; }
static int node(Doc *d,int type,char *s) {
    if(d->n==d->cap) { int c=d->cap?d->cap*2:64; J *v=realloc(d->v,(size_t)c*sizeof(*v)); if(!v){d->bad=1;free(s);return -1;} d->v=v;d->cap=c; }
    int i=d->n++; d->v[i]=(J){s,-1,-1,type}; return i;
}
static void utf8(char **p,unsigned v) {
    if(v<0x80) *(*p)++=(char)v;
    else if(v<0x800) { *(*p)++=(char)(0xc0|(v>>6)); *(*p)++=(char)(0x80|(v&63)); }
    else if(v<0x10000) { *(*p)++=(char)(0xe0|(v>>12)); *(*p)++=(char)(0x80|((v>>6)&63)); *(*p)++=(char)(0x80|(v&63)); }
    else { *(*p)++=(char)(0xf0|(v>>18)); *(*p)++=(char)(0x80|((v>>12)&63)); *(*p)++=(char)(0x80|((v>>6)&63)); *(*p)++=(char)(0x80|(v&63)); }
}
static int hex4(Doc *d,unsigned *v) {
    if(d->end-d->p<4)return 0;
    *v=0;
    for(int k=0;k<4;k++){ unsigned char c=(unsigned char)*d->p++; unsigned x=c>='0'&&c<='9'?c-'0':c>='a'&&c<='f'?c-'a'+10:c>='A'&&c<='F'?c-'A'+10:16; if(x==16)return 0;*v=(*v<<4)|x; }return 1;
}
static char *jstring(Doc *d) {
    if(d->p>=d->end || *d->p++!='"')return NULL;
    /* Size by the raw span to the closing quote: a decoded string is never
     * longer than its escaped form. Never allocate by remaining input; that is
     * quadratic over a document and fails on consoles without overcommit. */
    const char *q=d->p;while(q<d->end&&*q!='"'){if(*q=='\\'&&q+1<d->end)q++;q++;}
    char *s=malloc((size_t)(q-d->p)+1), *w=s;
    if(!s){d->bad=1;return NULL;}
    while(d->p<d->end) {
        unsigned char c=(unsigned char)*d->p++;
        if(c=='"'){*w=0;return s;}
        if(c<32){break;}
        if(c!='\\'){*w++=(char)c;continue;}
        if(d->p==d->end)break;
        c=(unsigned char)*d->p++;
        if(c=='u'){
            unsigned v,lo;if(!hex4(d,&v))break;
            if(v>=0xd800 && v<=0xdbff){if(d->end-d->p<2 || d->p[0]!='\\'||d->p[1]!='u')break;d->p+=2;if(!hex4(d,&lo)||lo<0xdc00||lo>0xdfff)break;v=0x10000+((v-0xd800)<<10)+(lo-0xdc00);}
            else if(v>=0xdc00&&v<=0xdfff)break;
            utf8(&w,v);continue;
        }
        const char *esc="\"\\/bfnrt", *hit=strchr(esc,c);
        if(!hit)break;
        static const char repl[]="\"\\/\b\f\n\r\t";
        *w++=repl[hit-esc];
    }
    free(s);d->bad=1;return NULL;
}
static int parse(Doc *d,int depth) {
    if(depth>64){d->bad=1;return -1;} ws(d);if(d->p==d->end){d->bad=1;return -1;}
    char c=*d->p;
    if(c=='{'||c=='['){d->p++;int i=node(d,c=='{'?JOBJ:JARR,NULL),last=-1;if(i<0)return -1;ws(d);
        if(d->p<d->end&&*d->p==(c=='{'?'}':']')){d->p++;return i;}
        for(;;){ws(d);int item;
            if(c=='{'){char *key=jstring(d);if(!key){d->bad=1;return -1;}for(int old=d->v[i].child;old>=0;old=d->v[old].next){if(!strcmp(key,d->v[old].s)){free(key);d->bad=1;return -1;}}item=node(d,JSTR,key);if(item<0)return -1;ws(d);if(d->p==d->end||*d->p++!=':'){d->bad=1;return -1;} int val=parse(d,depth+1);if(val<0)return -1;d->v[item].child=val;}
            else {item=parse(d,depth+1);if(item<0)return -1;}
            if(last<0)d->v[i].child=item;else d->v[last].next=item;last=item;ws(d);
            if(d->p==d->end){d->bad=1;return -1;}char sep=*d->p++;
            if(sep==(c=='{'?'}':']'))return i;
            if(sep!=','){d->bad=1;return -1;}
        }
    }
    if(c=='"'){char *s=jstring(d);return s?node(d,JSTR,s):-1;}
    if(c=='t'||c=='f'||c=='n'){const char *s=c=='t'?"true":c=='f'?"false":"null";size_t n=strlen(s);if((size_t)(d->end-d->p)<n||memcmp(d->p,s,n)){d->bad=1;return -1;}d->p+=n;char *value=NULL;if(c!='n'){value=malloc(n+1);if(!value){d->bad=1;return -1;}memcpy(value,s,n+1);}return node(d,c=='n'?JNULL:JBOOL,value);}
    const char *start=d->p;if(*d->p=='-')d->p++;
    if(d->p==d->end){d->bad=1;return -1;}
    if(*d->p=='0')d->p++;else if(*d->p>='1'&&*d->p<='9')while(d->p<d->end&&isdigit((unsigned char)*d->p))d->p++;else{d->bad=1;return -1;}
    if(d->p<d->end&&(*d->p=='.'||*d->p=='e'||*d->p=='E')){d->bad=1;return -1;}size_t n=(size_t)(d->p-start);char *s=malloc(n+1);if(!s){d->bad=1;return -1;}memcpy(s,start,n);s[n]=0;return node(d,JNUM,s);
}
static Doc *document(const char *p,size_t n){Doc *d=calloc(1,sizeof(*d));if(!d)return NULL;d->p=p;d->end=p+n;int root=parse(d,0);ws(d);if(root!=0||d->bad||d->p!=d->end){for(int i=0;i<d->n;i++)free(d->v[i].s);free(d->v);free(d);return NULL;}return d;}
static void docfree(Doc *d){if(!d)return;for(int i=0;i<d->n;i++)free(d->v[i].s);free(d->v);free(d);}
static int prop(const Doc *d,int obj,const char *key){if(obj<0||d->v[obj].type!=JOBJ)return -1;for(int i=d->v[obj].child;i>=0;i=d->v[i].next)if(!strcmp(d->v[i].s,key))return d->v[i].child;return -1;}
static const char *str(const Doc *d,int i){return i>=0&&d->v[i].type==JSTR?d->v[i].s:NULL;}
static const char *field(const Doc *d,int i,const char *k){return str(d,prop(d,i,k));}
static int number(const Doc *d,int i,uint64_t *v){if(i<0)return 0;const char *s=d->v[i].s;if(!s||(d->v[i].type!=JNUM&&d->v[i].type!=JSTR)||!*s||*s=='-')return 0;int base=10;if(s[0]=='0'&&s[1]=='x'){base=16;s+=2;if(!*s)return 0;}uint64_t x=0;for(;*s;s++){int h=*s>='0'&&*s<='9'?*s-'0':*s>='a'&&*s<='f'?*s-'a'+10:*s>='A'&&*s<='F'?*s-'A'+10:99;if(h>=base||x>(UINT64_MAX-(unsigned)h)/(unsigned)base)return 0;x=x*(unsigned)base+(unsigned)h;}*v=x;return 1;}
static int signed_add(const Doc *d,int i,uint64_t *v){if(i<0)return 0;const char *s=d->v[i].s;if(!s)return 0;if(*s!='-')return number(d,i,v);if(d->v[i].type!=JSTR||s[1]!='0'||s[2]!='x')return 0;uint64_t magnitude=0;const char *p=s+3;if(!*p)return 0;for(;*p;p++){int h=*p>='0'&&*p<='9'?*p-'0':*p>='a'&&*p<='f'?*p-'a'+10:*p>='A'&&*p<='F'?*p-'A'+10:99;if(h>=16||magnitude>(UINT64_MAX-(unsigned)h)/16)return 0;magnitude=magnitude*16+(unsigned)h;}*v=0-magnitude;return 1;}
static int numfield(const Doc *d,int i,const char *k,uint64_t *v){return number(d,prop(d,i,k),v);}
static int boolfield(const Doc *d,int obj,const char *key){int i=prop(d,obj,key);if(i<0)return 0;if(d->v[i].type!=JBOOL)return -1;return !strcmp(d->v[i].s,"true");}
static uint64_t le(const unsigned char *p,int n){uint64_t v=0;for(int i=n-1;i>=0;i--)v=(v<<8)|p[i];return v;}

enum {VAL_INT, VAL_BYTES, VAL_ROUTE};
typedef struct {int kind;uint64_t n, route[4];const char *bytes;} Val;
static int same(const Val *a,const Val *b){if(a->kind!=b->kind)return 0;if(a->kind==VAL_INT)return a->n==b->n;if(a->kind==VAL_BYTES)return !strcmp(a->bytes,b->bytes);for(int i=0;i<4;i++)if(a->route[i]!=b->route[i])return 0;return 1;}
typedef struct {uint64_t target,source;} DataRef;
typedef struct {Doc *d;int obj,state,status,recipe,registered,optional;Val value;int *lststatus;size_t *matches;Val *lstvalue;int *unchecked;int nlists;const char *reason;} Rec;
struct fwscan {const unsigned char *img,*pages;size_t size,text_end,data_start,page_count,page_size;uint64_t base;Doc **docs;int ndocs,dcap;Rec *rec;int nr,rcap,has_registry;unsigned char *refs,*owners,*multiple;size_t ref_len;DataRef *data_refs;size_t ndata,datacap;char **owned;int nowned,ownedcap;struct {char *key;uint64_t value;} *env;int nenv,envcap;int referenced_only;char error[160];};
static int fail(fwscan *f,const char *s){snprintf(f->error,sizeof(f->error),"%s",s);return -1;}
int fwscan_env(fwscan *f,const char *key,uint64_t value){if(!key||(strcmp(key,"firmware")&&strcmp(key,"soc_id")))return fail(f,"invalid environment key");for(int i=0;i<f->nenv;i++)if(!strcmp(f->env[i].key,key)){f->env[i].value=value;return 0;}if(f->nenv==f->envcap){int cap=f->envcap?f->envcap*2:4;void *p=realloc(f->env,(size_t)cap*sizeof(*f->env));if(!p)return fail(f,"out of memory");f->env=p;f->envcap=cap;}size_t len=strlen(key)+1;char *copy=malloc(len);if(!copy)return fail(f,"out of memory");memcpy(copy,key,len);f->env[f->nenv].key=copy;f->env[f->nenv++].value=value;return 0;}
static int own(fwscan *f,char *p){if(f->nowned==f->ownedcap){int cap=f->ownedcap?f->ownedcap*2:8;char **next=realloc(f->owned,(size_t)cap*sizeof(*next));if(!next){free(p);return fail(f,"out of memory");}f->owned=next;f->ownedcap=cap;}f->owned[f->nowned++]=p;return 0;}
const char *fwscan_error(const fwscan *f){return f->error;}
fwscan *fwscan_init(const unsigned char *img,size_t size,uint64_t base,size_t te,size_t ds){if(!img||te>size||ds>size||te>ds)return NULL;fwscan *f=calloc(1,sizeof(*f));if(f){f->img=img;f->size=size;f->base=base;f->text_end=te;f->data_start=ds;}return f;}
int fwscan_pages(fwscan *f,const unsigned char *p,size_t n,size_t ps){if(!p||!ps||f->size/ps+(f->size%ps!=0)>n)return fail(f,"invalid page bitmap");f->pages=p;f->page_count=n;f->page_size=ps;return 0;}
static int present(const fwscan *f,uint64_t at,size_t n){if(at>f->size||n>f->size-at)return 0;if(!f->pages||!n)return 1;size_t first=(size_t)at/f->page_size,last=((size_t)at+n-1)/f->page_size;for(size_t page=first;page<=last;page++)if(!f->pages[page])return 0;return 1;}
static int rawptr(const fwscan *f,uint64_t p,uint64_t *raw){if(p<f->base||p-f->base>=f->size)return 0;*raw=p-f->base;return 1;}
static int get(const fwscan *f,uint64_t p,int width,uint64_t *v){if(width<1||width>8||!present(f,p,(size_t)width))return 0;*v=le(f->img+p,width);return 1;}
static int get_range(const fwscan *f,uint64_t p,int width,uint64_t end,uint64_t *v){return p<=end&&(uint64_t)width<=end-p&&get(f,p,width,v);}
static int lookup(const fwscan *f,const char *id){if(!id)return -1;for(int i=0;i<f->nr;i++)if(!strcmp(field(f->rec[i].d,f->rec[i].obj,"id"),id))return i;return -1;}
static int addrec(fwscan *f,Doc *d,int i,int recipe){const char *id=field(d,i,"id");if(!id||lookup(f,id)>=0)return fail(f,"missing or duplicate recipe id");if(f->nr==f->rcap){int cap=f->rcap?f->rcap*2:64;Rec *r=realloc(f->rec,(size_t)cap*sizeof(*r));if(!r)return fail(f,"out of memory");f->rec=r;f->rcap=cap;}f->rec[f->nr++]=(Rec){.d=d,.obj=i,.recipe=recipe};return 0;}
int fwscan_load(fwscan *f,const char *json,size_t length){Doc *d=document(json,length);uint64_t schema=0;if(!d)return fail(f,"invalid JSON");if(!numfield(d,0,"schema",&schema)||schema!=1||!field(d,0,"family")){docfree(d);return fail(f,"invalid recipe fragment");}if(f->ndocs==f->dcap){int cap=f->dcap?f->dcap*2:8;Doc **p=realloc(f->docs,(size_t)cap*sizeof(*p));if(!p){docfree(d);return fail(f,"out of memory");}f->docs=p;f->dcap=cap;}f->docs[f->ndocs++]=d;
    const char *keys[]={"helpers","recipes"};for(int k=0;k<2;k++){int arr=prop(d,0,keys[k]);if(arr<0)continue;if(d->v[arr].type!=JARR)return fail(f,"recipe list is not an array");for(int i=d->v[arr].child;i>=0;i=d->v[i].next){const char *id=field(d,i,"id");if(!id||(k==0?strncmp(id,"h.",2)!=0:strncmp(id,"h.",2)==0)||addrec(f,d,i,1))return fail(f,"invalid recipe id");}}
    return 0;
}
int fwscan_registry(fwscan *f,const char *json,size_t length){Doc *d=document(json,length);uint64_t s;if(!d)return fail(f,"invalid registry JSON");if(!numfield(d,0,"schema",&s)||s!=1){docfree(d);return fail(f,"invalid registry schema");}int rows=prop(d,0,"records");if(rows<0||d->v[rows].type!=JARR){docfree(d);return fail(f,"invalid registry records");}/* Registry is retained as an independent document for its IDs. */
    if(f->ndocs==f->dcap){int c=f->dcap?f->dcap*2:8;Doc **p=realloc(f->docs,(size_t)c*sizeof(*p));if(!p){docfree(d);return fail(f,"out of memory");}f->docs=p;f->dcap=c;}f->docs[f->ndocs++]=d;
    f->has_registry=1;for(int i=d->v[rows].child;i>=0;i=d->v[i].next){const char *id=field(d,i,"id");if(!id||!strncmp(id,"h.",2))return fail(f,"invalid registry id");int idx=lookup(f,id);if(idx<0){if(addrec(f,d,i,0))return -1;idx=f->nr-1;}if(f->rec[idx].registered)return fail(f,"duplicate registry id");f->rec[idx].registered=1;f->rec[idx].optional=field(d,i,"optional")!=NULL;}return 0;
}
/* Pattern tokens are compiled once per scan, never per candidate position. */
typedef struct {int kind,width,min,max;uint64_t extra;char name[48];unsigned char byte;} Tok;
typedef struct {Tok t[512];int n,anchor,offset,max_offset;size_t minimum;} Pattern;
enum {EXACT=1,ANY,GAP,REL32,REL8,S8,S32,U8,U16,U32,U64};
typedef struct {char name[48];uint64_t value;} Capture;
static int pattern(const char *s,Pattern *p){memset(p,0,sizeof(*p));p->anchor=-1;size_t maximum=0;while(*s){while(*s==' ')s++;if(!*s)break;if(p->n==512)return 0;const char *e=strchr(s,' ');size_t n=e?(size_t)(e-s):strlen(s);Tok t={0};if(n==2&&s[0]=='?'&&s[1]=='?'){t.kind=ANY;t.width=1;}
        else if(n==2&&isxdigit((unsigned char)s[0])&&isxdigit((unsigned char)s[1])){unsigned x;char b[3]={s[0],s[1],0};if(sscanf(b,"%x",&x)!=1)return 0;t.kind=EXACT;t.width=1;t.byte=(unsigned char)x;if(p->anchor<0){p->anchor=p->n;p->offset=(int)p->minimum;p->max_offset=(int)maximum;}}
        else if(n>=6&&s[0]=='?'&&s[1]=='{'&&s[n-1]=='}'){unsigned a,b;char bfr[40];if(n>=sizeof(bfr))return 0;memcpy(bfr,s,n);bfr[n]=0;char tail;if(sscanf(bfr,"?{%u,%u}%c",&a,&b,&tail)!=2||a>b||b>4096)return 0;t.kind=GAP;t.min=(int)a;t.max=(int)b;}
        else if(n>4&&s[0]=='['&&s[n-1]==']'){const char *colon=memchr(s,':',n);if(!colon)return 0;size_t k=(size_t)(colon-s),name_len=n-k-2;if(k==6&&!memcmp(s+1,"rel32",5)){t.kind=REL32;t.width=4;}else if(k==5&&!memcmp(s+1,"rel8",4)){t.kind=REL8;t.width=1;}else if(k==3&&!memcmp(s+1,"s8",2)){t.kind=S8;t.width=1;}else if(k==4&&!memcmp(s+1,"s32",3)){t.kind=S32;t.width=4;}else if(k==3&&!memcmp(s+1,"u8",2)){t.kind=U8;t.width=1;}else if(k==4&&!memcmp(s+1,"u16",3)){t.kind=U16;t.width=2;}else if(k==4&&!memcmp(s+1,"u32",3)){t.kind=U32;t.width=4;}else if(k==4&&!memcmp(s+1,"u64",3)){t.kind=U64;t.width=8;}else return 0;
            const char *at=memchr(colon+1,'@',name_len);size_t len=at?(size_t)(at-colon-1):name_len;if(!len||len>=sizeof(t.name)||(at&&t.kind!=REL32))return 0;memcpy(t.name,colon+1,len);t.name[len]=0;for(size_t j=0;j<len;j++)if(!isalnum((unsigned char)t.name[j])&&t.name[j]!='_')return 0;if(at){char extra[32];size_t z=name_len-len-1;if(!z||z>=sizeof(extra))return 0;memcpy(extra,at+1,z);extra[z]=0;char *end;long long delta=strtoll(extra,&end,0);if(*end)return 0;t.extra=(uint64_t)delta;}
        }else return 0;
        p->minimum+=(size_t)(t.kind==GAP?t.min:t.width);maximum+=(size_t)(t.kind==GAP?t.max:t.width);p->t[p->n++]=t;s=e?e+1:s+n;
    }return p->n>0;
}
static int matchat(const fwscan *f,const Pattern *p,int ti,uint64_t pos,uint64_t end,Capture *cap,int *nc,uint64_t *finish){if(ti==p->n){*finish=pos;return 1;}Tok *t=(Tok *)&p->t[ti];if(t->kind==GAP){for(int k=t->min;k<=t->max;k++){if((uint64_t)k>end-pos)break;if(!present(f,pos,(size_t)k))continue;int saved=*nc;if(matchat(f,p,ti+1,pos+(unsigned)k,end,cap,nc,finish))return 1;*nc=saved;}return 0;}if(pos>end||(uint64_t)t->width>end-pos||!present(f,pos,(size_t)t->width))return 0;
    if(t->kind==EXACT&&f->img[pos]!=t->byte)return 0;
    if(t->kind>=REL32){uint64_t v=le(f->img+pos,t->width);if(t->kind==REL32)v=(uint64_t)((int64_t)(pos+4)+(int64_t)t->extra+(int32_t)v);else if(t->kind==REL8)v=(uint64_t)((int64_t)(pos+1)+(int8_t)v);else if(t->kind==S8)v=(uint64_t)(int64_t)(int8_t)v;else if(t->kind==S32)v=(uint64_t)(int64_t)(int32_t)v;
        if(*nc>=512)return 0;
        strcpy(cap[*nc].name,t->name);cap[(*nc)++].value=v;
    }return matchat(f,p,ti+1,pos+(unsigned)t->width,end,cap,nc,finish);
}
static int scope(fwscan *f,Doc *d,int o,uint64_t current,uint64_t *a,uint64_t *b){const char *in=field(d,o,"in");uint64_t len;if(!in)return 0;
    if(!strcmp(in,"text")){*a=0;*b=f->text_end;return 1;}if(!strcmp(in,"data")){*a=f->data_start;*b=f->size;return 1;}if(!strcmp(in,"all")){*a=0;*b=f->size;return 1;}
    if(strcmp(in,"func")&&strcmp(in,"range"))return 0;
    const char *of=field(d,o,!strcmp(in,"func")?"of":"from");if(!of||!numfield(d,o,"len",&len))return 0;
    if(!strcmp(of,"$"))*a=current;else {int idx=lookup(f,of);if(idx<0||f->rec[idx].status!=1||f->rec[idx].value.kind!=VAL_INT)return 0;*a=f->rec[idx].value.n;}
    if(*a>f->size||len>f->size-*a)return 0;
    *b=*a+len;return 1;
}
static int is_ref(const fwscan *f,uint64_t raw);
static int data_has(const fwscan *f,uint64_t target);
/* A pattern with "referenced": true counts only matches whose start is the
 * target of a code (RIP-relative/call) or data-pointer reference: a static
 * string the kernel uses, not a runtime copy that happens to land in .data/.bss
 * (process_dtor\0 matched twice in a live 10.60 snapshot, once in the dump). */
static int candidate(const fwscan *f,const Pattern *p,uint64_t pos,uint64_t end,
                     const char *take,const uint64_t *table,uint64_t *value,size_t *count,Capture cap[512]){
    int nc=0;uint64_t finish=0;
    if(!matchat(f,p,0,pos,end,cap,&nc,&finish))return 0;
    if(f->referenced_only&&!is_ref(f,pos)&&!data_has(f,pos))return 0;
    if(table){
        int j=0;for(;j<nc;j++)if(!strcmp(cap[j].name,"table"))break;
        if(j==nc||cap[j].value!=*table)return 0;
    }
    (*count)++;
    if(*count>1)return 1;
    if(!strcmp(take,"start"))*value=pos;
    else if(!strcmp(take,"end"))*value=finish;
    else {int j=0;for(;j<nc;j++)if(!strcmp(cap[j].name,take))break;if(j==nc)return -1;*value=cap[j].value;}
    return 0;
}
static const unsigned char *anchor_hit(const fwscan *f,const Pattern *p,uint64_t seek,uint64_t limit){
    while(seek<=limit){
        size_t upper=(size_t)(limit-seek+1);
        if(f->pages){
            size_t page=(size_t)seek/f->page_size;
            size_t page_end=(page+1)*f->page_size;
            if(!f->pages[page]){seek=page_end;continue;}
            if(upper>page_end-seek)upper=page_end-(size_t)seek;
        }
        const unsigned char *hit=memchr(f->img+seek,p->t[p->anchor].byte,upper);
        if(hit)return hit;
        seek+=upper;
    }
    return NULL;
}
static int scan_table(fwscan *f,const Pattern *p,uint64_t start,uint64_t end,const char *take,
                      const uint64_t *table,uint64_t *value,size_t *count){
    *count=0;if(end>f->size||start>end||p->minimum>end-start)return 0;
    uint64_t last=end-p->minimum;Capture cap[512];
    if(p->anchor>=0){
        uint64_t search=start+(unsigned)p->offset,limit=end-1;
        uint64_t tested_until=0;int tested=0;
        while(search<=limit){
            const unsigned char *hit=anchor_hit(f,p,search,limit);
            if(!hit)break;
            uint64_t h=(uint64_t)(hit-f->img);
            uint64_t lo=h>=(unsigned)p->max_offset?h-(unsigned)p->max_offset:0;
            uint64_t hi=h-(unsigned)p->offset;
            if(lo<start)lo=start;
            if(hi>last)hi=last;
            if(tested&&lo<=tested_until)lo=tested_until+1;
            if(lo<=hi){
                for(uint64_t pos=lo;pos<=hi;pos++){
                    int result=candidate(f,p,pos,end,take,table,value,count,cap);
                    if(result)return result;
                }
                tested_until=hi;tested=1;
            }
            search=h+1;
        }
    }else for(uint64_t pos=start;pos<=last;pos++){
        int result=candidate(f,p,pos,end,take,table,value,count,cap);
        if(result)return result;
    }
    return 1;
}
static int scan(fwscan *f,const Pattern *p,uint64_t start,uint64_t end,const char *take,uint64_t *value,size_t *count){
    return scan_table(f,p,start,end,take,NULL,value,count);
}
/* The code-reference bitmap excludes a thunk's own edge to a suitable landing.
 * Owners/multiple preserve the distinction between that edge and another thunk
 * which happens to target the same landing. Data pointers are kept separately. */
static void set_bit(unsigned char *bits,uint64_t at){bits[at>>3]|=(unsigned char)(1u<<(at&7));}
static int has_bit(const unsigned char *bits,uint64_t at){return bits[at>>3]&(1u<<(at&7));}
static void mark_ref(fwscan *f,int64_t target){if(target>=0&&(uint64_t)target<f->size)set_bit(f->refs,(uint64_t)target);}
static int is_ref(const fwscan *f,uint64_t raw){return has_bit(f->refs,raw)||has_bit(f->multiple,raw);}
static int compare_data(const void *a,const void *b){const DataRef *x=a,*y=b;if(x->target!=y->target)return x->target<y->target?-1:1;return x->source<y->source?-1:x->source>y->source?1:0;}
static int data_record(fwscan *f,uint64_t target,uint64_t source){
    if(f->ndata==f->datacap){size_t cap=f->datacap?f->datacap*2:1024;if(cap>SIZE_MAX/sizeof(*f->data_refs))return 0;DataRef *p=realloc(f->data_refs,cap*sizeof(*p));if(!p)return 0;f->data_refs=p;f->datacap=cap;}
    f->data_refs[f->ndata++]=(DataRef){target,source};return 1;
}
static size_t data_first(const fwscan *f,uint64_t target){size_t l=0,r=f->ndata;while(l<r){size_t mid=l+(r-l)/2;if(f->data_refs[mid].target<target)l=mid+1;else r=mid;}return l;}
static int data_has(const fwscan *f,uint64_t target){size_t i=data_first(f,target);return i<f->ndata&&f->data_refs[i].target==target;}
static int references(fwscan *f,size_t landing_len){
    if(f->refs&&f->ref_len==landing_len)return 1;
    free(f->refs);free(f->owners);free(f->multiple);f->refs=f->owners=f->multiple=NULL;
    free(f->data_refs);f->data_refs=NULL;f->ndata=f->datacap=0;
    size_t bits=f->size/8+1;f->refs=calloc(bits,1);f->owners=calloc(bits,1);f->multiple=calloc(bits,1);
    if(!f->refs||!f->owners||!f->multiple){fail(f,"reference index allocation failed");return 0;}
    f->ref_len=landing_len;
    for(size_t i=0;i<f->size;i++){
        if(!present(f,i,1))continue;
        if(i<f->text_end&&i+5<=f->text_end&&(f->img[i]==0xe8||f->img[i]==0xe9)&&present(f,i,5)){
            int64_t target=(int64_t)(i+5)+(int32_t)le(f->img+i+1,4);
            int own_edge=0;
            if(f->img[i]==0xe9&&i%8==0&&i+8<=f->text_end&&present(f,i,8)&&
               f->img[i+5]==0xcc&&f->img[i+6]==0xcc&&f->img[i+7]==0xcc&&
               target>=0&&(uint64_t)target<=f->size&&landing_len<=f->size-(uint64_t)target&&
               present(f,(uint64_t)target,landing_len)){
                own_edge=1;for(size_t j=0;j<landing_len;j++)if(f->img[(size_t)target+j]!=0xcc){own_edge=0;break;}
            }
            if(own_edge){if(has_bit(f->owners,(uint64_t)target))set_bit(f->multiple,(uint64_t)target);set_bit(f->owners,(uint64_t)target);}
            else mark_ref(f,target);
        }
        if(i+8<=f->size&&present(f,i,8)&&f->img[i+7]==(unsigned char)(f->base>>56)){
            uint64_t target;if(rawptr(f,le(f->img+i,8),&target)&&!data_record(f,target,i)){fail(f,"data reference allocation failed");return 0;}
        }
        if(i>=f->text_end)continue;
        /* Accept all possible ModRM 00/101 RIP operands, including REX/0f;
         * false positives fail closed instead of admitting a referenced slot. */
        size_t opcode=i;
        if(f->img[opcode]>=0x40&&f->img[opcode]<=0x4f)opcode++;
        if(opcode<f->text_end&&present(f,opcode,1)&&f->img[opcode]==0x0f)opcode++;
        if(opcode+6>f->text_end||!present(f,i,opcode+6-i))continue;
        unsigned char modrm=f->img[opcode+1];
        if((modrm&0xc7)!=0x05)continue;
        int immediate=0;
        switch(f->img[opcode]){case 0x80:case 0x83:case 0xc6:immediate=1;break;
            case 0x81:case 0xc7:immediate=4;break;default:break;}
        if(opcode+6+(size_t)immediate>f->text_end||!present(f,i,opcode+6+(size_t)immediate-i))continue;
        mark_ref(f,(int64_t)(opcode+6+(size_t)immediate)+(int32_t)le(f->img+opcode+2,4));
    }
    if(f->ndata>1)qsort(f->data_refs,f->ndata,sizeof(*f->data_refs),compare_data);
    return 1;
}
static int scalar_id(const fwscan *f,const char *id,uint64_t *out){int idx=lookup(f,id);if(idx<0||f->rec[idx].status!=1||f->rec[idx].value.kind!=VAL_INT)return 0;*out=f->rec[idx].value.n;return 1;}
static int route_index(const char *field){static const char *names[]={"table","entries","thunk","landing"};if(!field)return -1;for(int i=0;i<4;i++)if(!strcmp(field,names[i]))return i;return -1;}
enum {LS_MATCH=1,LS_NOMATCH,LS_AMBIG,LS_VALID,LS_DEP};
static int steps(fwscan *,Doc *,int,Val *,size_t *,int);
static int step(fwscan *f,Doc *d,int o,Val *v,size_t *matches,int depth){const char *op=field(d,o,"op");uint64_t n,a,b,x,y;if(!op)return LS_NOMATCH;
    if(!strcmp(op,"ref")){int r=lookup(f,field(d,o,"id"));if(r<0||f->rec[r].status!=1)return LS_DEP;*v=f->rec[r].value;return LS_MATCH;}
    if(!strcmp(op,"const")){if(!numfield(d,o,"value",&v->n))return LS_NOMATCH;v->kind=VAL_INT;return LS_MATCH;}
    if(!strcmp(op,"eq")){uint64_t mask=UINT64_MAX;if(v->kind!=VAL_INT||!numfield(d,o,"value",&n)||(prop(d,o,"mask")>=0&&!numfield(d,o,"mask",&mask))||(v->n&mask)!=n)return LS_NOMATCH;return LS_MATCH;}
    if(!strcmp(op,"env")){const char *key=field(d,o,"key");if(!key)return LS_NOMATCH;for(int i=0;i<f->nenv;i++)if(!strcmp(f->env[i].key,key)){v->kind=VAL_INT;v->n=f->env[i].value;return LS_MATCH;}return LS_NOMATCH;}
    if(!strcmp(op,"image")){const char *key=field(d,o,"key");if(!key)return LS_NOMATCH;
        if(!strcmp(key,"size"))v->n=f->size;
        else if(!strcmp(key,"text_end"))v->n=f->text_end;
        else if(!strcmp(key,"data_start"))v->n=f->data_start;
        else return LS_NOMATCH;
        v->kind=VAL_INT;return LS_MATCH;}
    if(!strcmp(op,"bytes")||!strcmp(op,"bytes_const")){
        const char *literal=field(d,o,"value");size_t length;
        if(!strcmp(op,"bytes")){literal=NULL;if(v->kind!=VAL_INT||!numfield(d,o,"len",&n)||n>SIZE_MAX/2||!present(f,v->n,(size_t)n))return LS_NOMATCH;length=(size_t)n;}
        else {if(!literal||strlen(literal)%2)return LS_NOMATCH;length=strlen(literal)/2;}
        if(length>SIZE_MAX/2-1)return LS_NOMATCH;
        char *encoded=malloc(length*2+1);if(!encoded){fail(f,"out of memory");return LS_NOMATCH;}
        static const char digits[]="0123456789abcdef";
        if(literal){for(size_t j=0;j<length*2;j++)if(!strchr(digits,literal[j])){free(encoded);return LS_NOMATCH;}memcpy(encoded,literal,length*2);}
        else for(size_t j=0;j<length;j++){unsigned ch=f->img[v->n+j];encoded[j*2]=digits[ch>>4];encoded[j*2+1]=digits[ch&15];}
        encoded[length*2]=0;if(own(f,encoded))return LS_NOMATCH;
        v->kind=VAL_BYTES;v->bytes=encoded;return LS_MATCH;
    }
    if(!strcmp(op,"add")){if(v->kind!=VAL_INT||!signed_add(d,prop(d,o,"n"),&n))return LS_NOMATCH;v->n+=n;return LS_MATCH;}
    if(!strcmp(op,"add_ref")){int neg=boolfield(d,o,"neg");if(v->kind!=VAL_INT||neg<0)return LS_NOMATCH;if(!scalar_id(f,field(d,o,"id"),&n))return LS_DEP;v->n+=neg?0-n:n;return LS_MATCH;}
    if(!strcmp(op,"pack")){
        int hi=prop(d,o,"high"),lo=prop(d,o,"low");
        Val upper={0},lower={0};
        size_t hits=0;
        int status=steps(f,d,hi,&upper,&hits,depth+1);
        if(status!=LS_MATCH)return status;
        hits=0;
        status=steps(f,d,lo,&lower,&hits,depth+1);
        if(status!=LS_MATCH)return status;
        /* Bit 63 tags the runtime-pair form; fixed masks have no tag. */
        if(upper.kind!=VAL_INT||lower.kind!=VAL_INT||
           upper.n>UINT32_MAX/2||lower.n>UINT32_MAX)return LS_NOMATCH;
        v->kind=VAL_INT;
        v->n=UINT64_C(0x8000000000000000)|(upper.n<<32)|lower.n;
        return LS_MATCH;
    }
    if(!strcmp(op,"thunk")){if(v->kind!=VAL_INT||!present(f,v->n,5)||f->img[v->n]!=0xe9)return LS_NOMATCH;v->n=(uint64_t)((int64_t)(v->n+5)+(int32_t)le(f->img+v->n+1,4));return LS_MATCH;}
    if(!strcmp(op,"read")){if(v->kind!=VAL_INT||!numfield(d,o,"width",&n)||(n!=1&&n!=2&&n!=4&&n!=8))return LS_NOMATCH;x=0;if(prop(d,o,"at_off")>=0&&!numfield(d,o,"at_off",&x))return LS_NOMATCH;if(UINT64_MAX-v->n<x||!get(f,v->n+x,(int)n,&y))return LS_NOMATCH;
        /* "end_ptr": the value must be a kernel pointer in [base, base+size], one-past-the-end included. */
        int end_ptr=boolfield(d,o,"end_ptr");if(end_ptr<0)return LS_NOMATCH;
        if(end_ptr){if(n!=8||y<f->base||y-f->base>f->size)return LS_NOMATCH;y-=f->base;}
        else if(n==8&&rawptr(f,y,&a))y=a;
        v->n=y;return LS_MATCH;}
    if(!strcmp(op,"table")){int r=lookup(f,field(d,o,"base"));if(r<0||f->rec[r].status!=1||f->rec[r].value.kind!=VAL_INT)return LS_DEP;uint64_t s,i,fieldoff;if(!numfield(d,o,"stride",&s)||!numfield(d,o,"index",&i)||!numfield(d,o,"field",&fieldoff)||(s&&i>UINT64_MAX/s))return LS_NOMATCH;x=s*i;if(UINT64_MAX-x<fieldoff||UINT64_MAX-f->rec[r].value.n<x+fieldoff||!get(f,f->rec[r].value.n+x+fieldoff,8,&y)||!rawptr(f,y,&a))return LS_NOMATCH;v->kind=VAL_INT;v->n=a;return LS_MATCH;}
    if(!strcmp(op,"pattern")){const char *bytes=field(d,o,"bytes"),*take=field(d,o,"take");Pattern p;int referenced=boolfield(d,o,"referenced");if(!bytes||!take||referenced<0||!pattern(bytes,&p)||!scope(f,d,prop(d,o,"scope"),v->n,&a,&b))return LS_NOMATCH;if(referenced&&!references(f,f->ref_len?f->ref_len:32))return LS_NOMATCH;f->referenced_only=referenced;int result=scan(f,&p,a,b,take,&y,matches);f->referenced_only=0;if(result<0)return LS_NOMATCH;if(*matches!=1)return *matches?LS_AMBIG:LS_NOMATCH;n=1;if(prop(d,o,"align")>=0&&!numfield(d,o,"align",&n))return LS_NOMATCH;if(!n||y%n)return LS_NOMATCH;v->kind=VAL_INT;v->n=y;return LS_MATCH;}
    if(!strcmp(op,"cfi_return")){
        const char *bytes=field(d,o,"bytes");
        Pattern p;uint64_t table;
        if(!scalar_id(f,field(d,o,"table"),&table))return LS_DEP;
        if(!bytes||!pattern(bytes,&p)||!scope(f,d,prop(d,o,"scope"),v->n,&a,&b))return LS_NOMATCH;
        int result=scan_table(f,&p,a,b,"end",&table,&y,matches);
        if(result<0)return LS_NOMATCH;
        if(*matches!=1)return *matches?LS_AMBIG:LS_NOMATCH;
        v->kind=VAL_INT;v->n=y;return LS_MATCH;
    }
    if(!strcmp(op,"xref_u64")){if(v->kind!=VAL_INT||strcmp(field(d,o,"to")?field(d,o,"to"):"","$")||!scope(f,d,prop(d,o,"scope"),v->n,&a,&b)||v->n>=f->size||UINT64_MAX-f->base<v->n)return LS_NOMATCH;n=0;for(uint64_t off=(a+7)&~UINT64_C(7);off<=b&&b-off>=8;off+=8){if(present(f,off,8)&&le(f->img+off,8)==f->base+v->n){n++;y=off;if(n>1)break;}}*matches=(size_t)n;if(n!=1)return n?LS_AMBIG:LS_NOMATCH;v->n=y;return LS_MATCH;}
    if(!strcmp(op,"route_field")){int index=route_index(field(d,o,"field"));if(index<0||v->kind!=VAL_ROUTE)return LS_NOMATCH;v->n=v->route[index];v->kind=VAL_INT;return LS_MATCH;}
    if(!strcmp(op,"route")){
        static const char *keys[]={"table","entries","thunk","landing"};
        for(int i=0;i<4;i++)if(!scalar_id(f,field(d,o,keys[i]),&v->route[i]))return LS_DEP;
        v->kind=VAL_ROUTE;return LS_MATCH;
    }
    if(!strcmp(op,"cfi_route")){
        uint64_t table,entries,rank,landing_len;
        if(!scalar_id(f,field(d,o,"table"),&table)||!scalar_id(f,field(d,o,"entries"),&entries))return LS_DEP;
        if(!numfield(d,o,"rank",&rank)||!numfield(d,o,"landing_len",&landing_len)||!landing_len||landing_len>f->size)return LS_NOMATCH;
        int excluded=prop(d,o,"exclude");if(excluded<0||d->v[excluded].type!=JARR)return LS_NOMATCH;
        for(int id=d->v[excluded].child;id>=0;id=d->v[id].next){int other=lookup(f,str(d,id));if(other<0||f->rec[other].status!=1)return LS_DEP;if(f->rec[other].value.kind!=VAL_ROUTE)return LS_NOMATCH;}
        int forbid=boolfield(d,o,"forbid_data_refs"),gated=boolfield(d,o,"gated");
        int allow_code_refs=boolfield(d,o,"allow_code_refs");
        if(forbid<0||gated<0||allow_code_refs<0||(allow_code_refs&&!gated)||
           (gated&&landing_len<PS5_CFI_GATED_CODE_BYTES)||table>f->size||
           entries>(f->size-table)/8||!references(f,(size_t)landing_len))return LS_NOMATCH;
        uint64_t chosen=0;
        for(uint64_t i=0;i<entries;i++){
            uint64_t thunk=table+i*8,landing;
            if(!present(f,thunk,8)||f->img[thunk]!=0xe9||f->img[thunk+5]!=0xcc||f->img[thunk+6]!=0xcc||f->img[thunk+7]!=0xcc)continue;
            int64_t target=(int64_t)(thunk+5)+(int32_t)le(f->img+thunk+1,4);
            if(target<0||(uint64_t)target>f->size||landing_len>f->size-(uint64_t)target)continue;
            landing=(uint64_t)target;
            if(!present(f,landing,(size_t)landing_len)||(!allow_code_refs&&(is_ref(f,thunk)||is_ref(f,landing)))||(forbid&&(data_has(f,thunk)||data_has(f,landing))))continue;
            int clean=1;for(uint64_t j=0;j<landing_len;j++)if(f->img[landing+j]!=0xcc){clean=0;break;}
            if(!clean)continue;
            for(int id=d->v[excluded].child;id>=0;id=d->v[id].next){Val *other=&f->rec[lookup(f,str(d,id))].value;if(other->route[2]==thunk||other->route[3]==landing){clean=0;break;}}
            if(!clean)continue;
            if(chosen++!=rank)continue;
            v->kind=VAL_ROUTE;v->route[0]=table;v->route[1]=entries;v->route[2]=thunk;v->route[3]=landing;
            *matches=1;return LS_MATCH;
        }
        *matches=(size_t)chosen;return LS_NOMATCH;
    }
    if(!strcmp(op,"struct_scan")){uint64_t stride,count,found=0;if(v->kind!=VAL_INT||!scope(f,d,prop(d,o,"scope"),v->n,&a,&b)||!numfield(d,o,"stride",&stride)||!numfield(d,o,"count",&count)||!stride||!count||count>1000000||stride>(UINT64_MAX/count))return LS_NOMATCH;int elems=prop(d,o,"elems"),ptrs=prop(d,o,"kptr");if(elems<0||d->v[elems].type!=JARR||ptrs<0||d->v[ptrs].type!=JARR)return LS_NOMATCH;n=0;uint64_t span=(count-1)*stride+1;for(uint64_t pos=a;pos<=b&&b-pos>=span;pos++){int ok=1;for(int e=d->v[elems].child;e>=0&&ok;e=d->v[e].next){uint64_t off,width,eq;if(!numfield(d,e,"off",&off)||!numfield(d,e,"width",&width)||(width!=1&&width!=2&&width!=4&&width!=8)){ok=0;break;}int seq=prop(d,e,"seq");if(seq>=0&&d->v[seq].type!=JARR){ok=0;break;}int si=seq>=0?d->v[seq].child:-1;if(seq<0&&!numfield(d,e,"eq",&eq)){ok=0;break;}for(uint64_t j=0;j<count;j++){if(seq>=0){if(si<0||!number(d,si,&eq)){ok=0;break;}si=d->v[si].next;}if(off>UINT64_MAX-pos-j*stride||!get_range(f,pos+j*stride+off,(int)width,b,&x)||x!=eq){ok=0;break;}}if(seq>=0&&si>=0)ok=0;}
            for(int q=d->v[ptrs].child;q>=0&&ok;q=d->v[q].next){uint64_t off;if(!number(d,q,&off)){ok=0;break;}for(uint64_t j=0;j<count;j++){if(off>UINT64_MAX-pos-j*stride||!get_range(f,pos+j*stride+off,8,b,&x)||!rawptr(f,x,&y)){ok=0;break;}}}
            if(ok){n++;found=pos;if(n>1)break;}}
        *matches=(size_t)n;if(n!=1)return n?LS_AMBIG:LS_NOMATCH;v->n=found;return LS_MATCH;}
    if(!strcmp(op,"variant")){int arr=prop(d,o,"variants");if(arr<0||d->v[arr].type!=JARR||depth>16)return LS_NOMATCH;int successes=0,dep=0;for(int i=d->v[arr].child;i>=0;i=d->v[i].next){Val candidate=*v;uint64_t k;size_t ignored=0;int r=steps(f,d,prop(d,i,"steps"),&candidate,&ignored,depth+1);if(r==LS_MATCH){if(!numfield(d,i,"n",&k))return LS_NOMATCH;successes++;y=k;}if(r==LS_DEP)dep=1;}if(successes!=1)return successes>1?LS_AMBIG:dep?LS_DEP:LS_NOMATCH;v->kind=VAL_INT;v->n=y;return LS_MATCH;}
    return LS_NOMATCH;
}
static int steps(fwscan *f,Doc *d,int list,Val *value,size_t *matches,int depth){if(list<0||d->v[list].type!=JARR)return LS_NOMATCH;for(int i=d->v[list].child;i>=0;i=d->v[i].next){int r=step(f,d,i,value,matches,depth);if(r!=LS_MATCH)return r;}return LS_MATCH;}
static int validators(fwscan *f,Doc *d,int obj,const Val *val,int *unchecked){int arr=prop(d,obj,"validators");if(arr<0)return LS_MATCH;if(d->v[arr].type!=JARR)return LS_VALID;uint64_t v=val->n;for(int i=d->v[arr].child;i>=0;i=d->v[i].next){const char *type=field(d,i,"v");uint64_t n,x,a,b;if(!type)return LS_VALID;
        if(!strcmp(type,"in_text")){if(val->kind!=VAL_INT||v>=f->text_end)return LS_VALID;}
        else if(!strcmp(type,"in_data")){if(val->kind!=VAL_INT||v<f->data_start||v>=f->size)return LS_VALID;}
        else if(!strcmp(type,"func_start")){if(val->kind!=VAL_INT||v>=f->text_end||v%16)return LS_VALID;if(v&&present(f,v-1,1)){unsigned char c=f->img[v-1];if(c!=0xcc&&c!=0xc3&&c!=0x90&&c!=0x00&&!(v>=2&&f->img[v-2]==0x0f&&c==0x0b)&&!(v>=2&&f->img[v-2]==0xeb)&&!(v>=5&&f->img[v-5]==0xe9))return LS_VALID;}}
        else if(!strcmp(type,"lt")){if(val->kind!=VAL_INT||!numfield(d,i,"n",&n)||v>=n)return LS_VALID;}
        else if(!strcmp(type,"agree")){int r=lookup(f,field(d,i,"id"));if(r<0||f->rec[r].status!=1)return LS_DEP;if(!same(val,&f->rec[r].value))return LS_VALID;}
        else if(!strcmp(type,"value")){if(val->kind!=VAL_INT||!numfield(d,i,"width",&n)||(n!=1&&n!=2&&n!=4&&n!=8))return LS_VALID;if(!present(f,v,(size_t)n)){if(v<=f->size&&n<=f->size-v&&f->pages){(*unchecked)++;continue;}return LS_VALID;}x=le(f->img+v,(int)n);if(prop(d,i,"eq")>=0&&(!numfield(d,i,"eq",&n)||x!=n))return LS_VALID;if(prop(d,i,"min")>=0&&(!numfield(d,i,"min",&n)||x<n))return LS_VALID;if(prop(d,i,"max")>=0&&(!numfield(d,i,"max",&n)||x>n))return LS_VALID;}
        else if(!strcmp(type,"pattern")){Pattern p;const char *s=field(d,i,"bytes");size_t hits=0;if(!s||!pattern(s,&p)||!scope(f,d,prop(d,i,"scope"),v,&a,&b)||scan(f,&p,a,b,"start",&x,&hits)<0||hits!=1)return LS_VALID;}
        else return LS_VALID;
    }return LS_MATCH;}
static int resolve_one(fwscan *f,int idx){Rec *r=&f->rec[idx];if(r->state==2)return 0;if(r->state==1)return fail(f,"dependency cycle");r->state=1;Doc *d=r->d;int deps=prop(d,r->obj,"deps"),dep_failed=0;if(deps>=0){if(d->v[deps].type!=JARR)return fail(f,"invalid deps");for(int i=d->v[deps].child;i>=0;i=d->v[i].next){int j=lookup(f,str(d,i));if(j<0){dep_failed=1;continue;}if(resolve_one(f,j))return -1;if(f->rec[j].status!=1)dep_failed=1;}}
    int alt=prop(d,r->obj,"alternates"),n=r->recipe?1:0;if(alt>=0){if(d->v[alt].type!=JARR)return fail(f,"invalid alternates");for(int i=d->v[alt].child;i>=0;i=d->v[i].next)n++;}r->nlists=n;
    if(n){r->lststatus=calloc((size_t)n,sizeof(int));r->matches=calloc((size_t)n,sizeof(size_t));r->lstvalue=calloc((size_t)n,sizeof(Val));r->unchecked=calloc((size_t)n,sizeof(int));if(!r->lststatus||!r->matches||!r->lstvalue||!r->unchecked)return fail(f,"out of memory");}
    if(!r->recipe){r->reason="norecipe";r->status=2;}
    else if(dep_failed){r->reason="dep";r->status=2;for(int k=0;k<n;k++)r->lststatus[k]=LS_DEP;}
    else {int k=0,success=0,conflict=0,ambiguous=0;for(int i=-1;;){int list=i<0?prop(d,r->obj,"trunk"):prop(d,i,"steps");Val value={0};size_t matches=0;int st=steps(f,d,list,&value,&matches,0);if(st==LS_MATCH)st=validators(f,d,r->obj,&value,&r->unchecked[k]);r->lststatus[k]=st;r->matches[k]=matches;r->lstvalue[k]=value;if(st==LS_MATCH){if(success&&!same(&r->value,&value))conflict=1;r->value=value;success++;}if(st==LS_AMBIG)ambiguous=1;k++;if(k==n)break;if(i<0)i=d->v[alt].child;else i=d->v[i].next;}
        r->status=conflict?3:success?1:2;r->reason=conflict?"conflict":success?"":ambiguous?"ambiguous":"nomatch";
    }r->state=2;return 0;
}
int fwscan_resolve(fwscan *f){
    for(int i=0;i<f->nr;i++)if(resolve_one(f,i))return -1;
    if(f->error[0])return -1;
    for(int i=0;i<f->nr;i++)if(f->rec[i].status==1&&f->rec[i].value.kind==VAL_ROUTE)
        return references(f,f->ref_len?f->ref_len:32)?0:-1;
    return 0;
}
void fwscan_free(fwscan *f){if(!f)return;for(int i=0;i<f->ndocs;i++)docfree(f->docs[i]);free(f->docs);for(int i=0;i<f->nr;i++){free(f->rec[i].lststatus);free(f->rec[i].matches);free(f->rec[i].lstvalue);free(f->rec[i].unchecked);}free(f->rec);free(f->refs);free(f->owners);free(f->multiple);free(f->data_refs);for(int i=0;i<f->nowned;i++)free(f->owned[i]);free(f->owned);for(int i=0;i<f->nenv;i++)free(f->env[i].key);free(f->env);free(f);}
/* JSON writer, including escaped arbitrary recipe IDs. */
typedef struct {char *s;size_t n,cap;int failed;} Out;
static int append(Out *o,const char *s){if(o->failed)return 0;size_t len=strlen(s);if(len>=SIZE_MAX-o->n){o->failed=1;return 0;}size_t need=o->n+len+1;if(need>o->cap){size_t cap=o->cap?o->cap*2:1024;while(cap<need){if(cap>SIZE_MAX/2){cap=need;break;}cap*=2;}char *p=realloc(o->s,cap);if(!p){o->failed=1;return 0;}o->s=p;o->cap=cap;}memcpy(o->s+o->n,s,len+1);o->n+=len;return 1;}
static void quoted(Out *o,const char *s){append(o,"\"");for(;*s;s++){char buf[8];unsigned char c=(unsigned char)*s;if(c=='"'||c=='\\'){buf[0]='\\';buf[1]=(char)c;buf[2]=0;append(o,buf);}else if(c<32){snprintf(buf,sizeof(buf),"\\u%04x",c);append(o,buf);}else{buf[0]=(char)c;buf[1]=0;append(o,buf);}}append(o,"\"");}
static void hexout(Out *o,uint64_t n){char b[32];snprintf(b,sizeof(b),"\"0x%" PRIx64 "\"",n);append(o,b);}
static void emit_value(Out *o,const Val *v){
    if(v->kind==VAL_INT){hexout(o,v->n);return;}
    if(v->kind==VAL_BYTES){quoted(o,v->bytes);return;}
    static const char *names[]={"table","entries","thunk","landing"};
    append(o,"{");for(int i=0;i<4;i++){if(i)append(o,",");quoted(o,names[i]);append(o,":");hexout(o,v->route[i]);}append(o,"}");
}
static void emit_data_refs(Out *o,const fwscan *f,const Val *v){
    int emitted=0;append(o,"[");
    for(int which=2;which<=3;which++){
        uint64_t target=v->route[which];
        if(which==3&&target==v->route[2])continue;
        for(size_t i=data_first(f,target);i<f->ndata&&f->data_refs[i].target==target;i++){
            if(emitted++)append(o,",");
            hexout(o,f->data_refs[i].source);
        }
    }
    append(o,"]");
}
char *fwscan_emit(const fwscan *f,const char sha[65]){Out o={0};int resolved=0,unresolved=0,conflict=0,norecipe=0,go=1;for(int i=0;i<f->nr;i++){Rec *r=&f->rec[i];if(!strncmp(field(r->d,r->obj,"id"),"h.",2))continue;if(r->status==1)resolved++;else if(r->status==3)conflict++;else unresolved++;if(!r->recipe)norecipe++;if((!f->has_registry||r->registered)&&!r->optional&&r->status!=1)go=0;}
    append(&o,"{\"schema\":1,\"image\":{\"sha256\":");quoted(&o,sha);append(&o,",\"size\":");char b[80];snprintf(b,sizeof(b),"%zu",f->size);append(&o,b);append(&o,",\"base\":");hexout(&o,f->base);append(&o,"},\"go\":");append(&o,go?"true":"false");snprintf(b,sizeof(b),",\"counts\":{\"resolved\":%d,\"unresolved\":%d,\"conflict\":%d,\"norecipe\":%d},\"ids\":{",resolved,unresolved,conflict,norecipe);append(&o,b);
    int emitted=0;
    for(int i=0;i<f->nr;i++){
        Rec *r=&f->rec[i];
        if(!strncmp(field(r->d,r->obj,"id"),"h.",2))continue;
        if(emitted++)append(&o,",");
        quoted(&o,field(r->d,r->obj,"id"));append(&o,":{\"status\":");
        quoted(&o,r->status==1?"resolved":r->status==3?"conflict":"unresolved");
        append(&o,",\"value\":");
        if(r->status==1)emit_value(&o,&r->value);else append(&o,"null");
        append(&o,",\"reason\":");
        if(r->status==1)append(&o,"null");else quoted(&o,r->reason?r->reason:"nomatch");
        append(&o,",\"lists\":[");
        for(int k=0;k<r->nlists;k++){
            if(k)append(&o,",");
            char which[32];if(k)snprintf(which,sizeof(which),"alt%d",k-1);else strcpy(which,"trunk");
            append(&o,"{\"which\":");quoted(&o,which);
            append(&o,",\"status\":");
            int s=r->lststatus[k];quoted(&o,s==LS_MATCH?"match":s==LS_AMBIG?"ambiguous":s==LS_VALID?"validator":s==LS_DEP?"dep":"nomatch");
            snprintf(b,sizeof(b),",\"matches\":%zu,\"value\":",r->matches[k]);append(&o,b);
            if(s==LS_MATCH)emit_value(&o,&r->lstvalue[k]);else append(&o,"null");
            snprintf(b,sizeof(b),",\"unchecked\":%d}",r->unchecked[k]);append(&o,b);
        }
        append(&o,"]");
        if(r->status==1&&r->value.kind==VAL_ROUTE){append(&o,",\"data_refs\":");emit_data_refs(&o,f,&r->value);}
        append(&o,"}");
    }
    append(&o,"}}");if(o.failed){free(o.s);return NULL;}return o.s;
}
/* SHA-256; streamed in 64-byte blocks, no image-sized temporary storage. */
static uint32_t rr(uint32_t x,unsigned n){return (x>>n)|(x<<(32-n));}
static void block(uint32_t h[8],const unsigned char *p){static const uint32_t k[64]={0x428a2f98,0x71374491,0xb5c0fbcf,0xe9b5dba5,0x3956c25b,0x59f111f1,0x923f82a4,0xab1c5ed5,0xd807aa98,0x12835b01,0x243185be,0x550c7dc3,0x72be5d74,0x80deb1fe,0x9bdc06a7,0xc19bf174,0xe49b69c1,0xefbe4786,0x0fc19dc6,0x240ca1cc,0x2de92c6f,0x4a7484aa,0x5cb0a9dc,0x76f988da,0x983e5152,0xa831c66d,0xb00327c8,0xbf597fc7,0xc6e00bf3,0xd5a79147,0x06ca6351,0x14292967,0x27b70a85,0x2e1b2138,0x4d2c6dfc,0x53380d13,0x650a7354,0x766a0abb,0x81c2c92e,0x92722c85,0xa2bfe8a1,0xa81a664b,0xc24b8b70,0xc76c51a3,0xd192e819,0xd6990624,0xf40e3585,0x106aa070,0x19a4c116,0x1e376c08,0x2748774c,0x34b0bcb5,0x391c0cb3,0x4ed8aa4a,0x5b9cca4f,0x682e6ff3,0x748f82ee,0x78a5636f,0x84c87814,0x8cc70208,0x90befffa,0xa4506ceb,0xbef9a3f7,0xc67178f2};uint32_t w[64];for(int i=0;i<16;i++)w[i]=(uint32_t)p[4*i]<<24|(uint32_t)p[4*i+1]<<16|(uint32_t)p[4*i+2]<<8|p[4*i+3];for(int i=16;i<64;i++)w[i]=w[i-16]+(rr(w[i-15],7)^rr(w[i-15],18)^(w[i-15]>>3))+w[i-7]+(rr(w[i-2],17)^rr(w[i-2],19)^(w[i-2]>>10));uint32_t a=h[0],b=h[1],c=h[2],d=h[3],e=h[4],f=h[5],g=h[6],z=h[7];for(int i=0;i<64;i++){uint32_t t1=z+(rr(e,6)^rr(e,11)^rr(e,25))+((e&f)^(~e&g))+k[i]+w[i],t2=(rr(a,2)^rr(a,13)^rr(a,22))+((a&b)^(a&c)^(b&c));z=g;g=f;f=e;e=d+t1;d=c;c=b;b=a;a=t1+t2;}h[0]+=a;h[1]+=b;h[2]+=c;h[3]+=d;h[4]+=e;h[5]+=f;h[6]+=g;h[7]+=z;}
void fwscan_sha256(const unsigned char *p,size_t size,char out[65]){uint32_t h[8]={0x6a09e667,0xbb67ae85,0x3c6ef372,0xa54ff53a,0x510e527f,0x9b05688c,0x1f83d9ab,0x5be0cd19};size_t i=0;for(;size-i>=64;i+=64)block(h,p+i);unsigned char tail[128]={0};size_t rem=size-i;memcpy(tail,p+i,rem);tail[rem]=0x80;size_t total=rem+1+8<=64?64:128;uint64_t bits=(uint64_t)size*8;for(int j=0;j<8;j++)tail[total-1-j]=(unsigned char)(bits>>(8*j));block(h,tail);if(total==128)block(h,tail+64);for(int j=0;j<8;j++)snprintf(out+j*8,9,"%08x",h[j]);}
/* Resident CFI route landings. The module loader's four pairs, the core's and
 * the interface module's routes each rewrite an int3 landing that an unchanged
 * `e9 rel32 cc cc cc` jump-table thunk targets, and the stub stays while its
 * module is installed (the next session of the boot re-arms it). Every writer
 * verifies the whole landing is int3 before writing, and the recognised forms
 * end in int3, so the original bytes of an exactly matched stub are int3.
 * Only operand fields vary: the movabs handler must be a canonical kernel
 * address outside the image (module code lives in kernel-allocated memory) and
 * each gate return PC must follow an indirect register call in text. Anything
 * else stays as found. Only the caller's copy is written, never the kernel. */
#define ROUTE_LANDING_BYTES 32u   /* loader FW1060_LANDING_BYTES, core/interface PS5_ROUTE_LANDING_BYTES */
static int span(const unsigned char *pages,size_t page_size,size_t limit,size_t at,size_t n){
    if(at>limit||n>limit-at)return 0;
    if(!pages||!n)return 1;
    for(size_t page=at/page_size;page<=(at+n-1)/page_size;page++)if(!pages[page])return 0;
    return 1;}
static int module_handler(uint64_t handler,uint64_t base,size_t size){
    return handler>>47==0x1ffff&&!(handler>=base&&handler-base<size);}
static int call_return(const unsigned char *img,const unsigned char *pages,size_t page_size,size_t text_end,int64_t pc){
    return pc>=2&&(uint64_t)pc<text_end&&span(pages,page_size,text_end,(size_t)pc-2,2)&&
           img[pc-2]==0xff&&(img[pc-1]&0xf8)==0xd0;}
size_t fwscan_restore_landings(unsigned char *img,size_t size,size_t text_end,uint64_t base,
                               const unsigned char *pages,size_t page_size){
    size_t restored=0;
    if(!img||text_end>size||(pages&&!page_size))return 0;
    for(size_t i=0;i+8<=text_end;i+=8){
        if(!span(pages,page_size,text_end,i,8)||img[i]!=0xe9||img[i+5]!=0xcc||img[i+6]!=0xcc||img[i+7]!=0xcc)continue;
        int64_t target=(int64_t)(i+5)+(int32_t)le(img+i+1,4);
        if(target<0||(uint64_t)target>=text_end)continue;
        size_t at=(size_t)target,length=0;unsigned char want[PS5_CFI_GATED_BYTES];
        if(span(pages,page_size,text_end,at,ROUTE_LANDING_BYTES)&&img[at]==0x48&&img[at+1]==0xb8){
            /* movabs rax, handler; jmp rax; int3 to the end of the landing */
            memset(want,0xcc,ROUTE_LANDING_BYTES);want[0]=0x48;want[1]=0xb8;memcpy(want+2,img+at+2,8);want[10]=0xff;want[11]=0xe0;
            if(module_handler(le(img+at+2,8),base,size)&&!memcmp(img+at,want,ROUTE_LANDING_BYTES))length=ROUTE_LANDING_BYTES;
        } else if(span(pages,page_size,text_end,at,PS5_CFI_GATED_BYTES)&&img[at]==0x48&&img[at+1]==0x8b){
            /* the two-return-PC gate, re-encoded by its own writer from the observed operands */
            int64_t first=(int64_t)at+11+(int32_t)le(img+at+7,4),second=(int64_t)at+23+(int32_t)le(img+at+19,4);
            uint64_t handler=le(img+at+30,8);
            if(module_handler(handler,base,size)&&
               call_return(img,pages,page_size,text_end,first)&&call_return(img,pages,page_size,text_end,second)&&
               !ps5_cfi_gated_bytes(want,base+at,handler,base+(uint64_t)first,base+(uint64_t)second)&&
               !memcmp(img+at,want,PS5_CFI_GATED_BYTES))length=PS5_CFI_GATED_BYTES;
        }
        if(length){memset(img+at,0xcc,length);restored++;}
    }
    return restored;
}
