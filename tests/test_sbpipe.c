#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <pthread.h>
#include <signal.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/syscall.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#define DEV "/dev/sbpipe0"
#define CAP 4096
#define CHECK(c) do { if (!(c)) { fprintf(stderr,"FAIL %s:%d: %s (errno=%d)\n",__FILE__,__LINE__,#c,errno); exit(1); } } while (0)
static int op(const char *path, int flags) { int fd=open(path,flags); CHECK(fd>=0); return fd; }
static void cl(int fd) { CHECK(close(fd)==0); }
static void put(int fd,const void *p,size_t n) { CHECK(write(fd,p,n)==(ssize_t)n); }
static void get(int fd,void *p,size_t n) { CHECK(read(fd,p,n)==(ssize_t)n); }
static void err(ssize_t r,int e) { CHECK(r==-1 && errno==e); }
static void pause_ms(long ms) { struct timespec t={ms/1000,ms%1000*1000000}; while(nanosleep(&t,&t)<0 && errno==EINTR) {} }
static double now(void) { struct timespec t; CHECK(clock_gettime(CLOCK_MONOTONIC,&t)==0); return t.tv_sec+t.tv_nsec/1e9; }
static void drain(const char *path) { char b[CAP]; int fd=op(path,O_RDONLY|O_NONBLOCK); ssize_t n; do { n=read(fd,b,sizeof b); } while(n>0); CHECK(n==0); cl(fd); }
static void fill(int fd,size_t n) { char b[CAP]; memset(b,'F',sizeof b); put(fd,b,n); }
static void basic(void) { char b[32]; int w=op(DEV,O_WRONLY),r=op(DEV,O_RDONLY); put(w,"ABCDEFGHIJ",10); get(r,b,4); CHECK(!memcmp(b,"ABCD",4)); cl(w); CHECK(read(r,b,sizeof b)==6); CHECK(!memcmp(b,"EFGHIJ",6)); CHECK(read(r,b,1)==0); cl(r); }
static void wrap(void) { unsigned char a[CAP],b[CAP],c[100]; for(size_t i=0;i<CAP;i++) a[i]=(unsigned char)(i*17+3); memset(c,0x5a,sizeof c); int fd=op(DEV,O_RDWR); put(fd,a,CAP-20); get(fd,b,CAP-40); CHECK(!memcmp(a,b,CAP-40)); put(fd,c,sizeof c); get(fd,b,120); CHECK(!memcmp(b,a+CAP-40,20)); CHECK(!memcmp(b+20,c,100)); cl(fd); }
static void partial(void) { char b[CAP+100]; memset(b,'P',sizeof b); int fd=op(DEV,O_RDWR); CHECK(write(fd,b,sizeof b)==CAP); get(fd,b,CAP); for(int i=0;i<CAP;i++) CHECK(b[i]=='P'); cl(fd); }
struct job { int fd,wr; size_t len; char b[64]; ssize_t ret; int error; atomic_int started,done; };
static void *worker(void *arg) { struct job *j=arg; atomic_store(&j->started,1); j->ret=j->wr?write(j->fd,j->b,j->len):read(j->fd,j->b,j->len); j->error=errno; atomic_store(&j->done,1); return NULL; }
static pthread_t start(struct job *j) { pthread_t t; atomic_init(&j->started,0); atomic_init(&j->done,0); CHECK(!pthread_create(&t,NULL,worker,j)); while(!atomic_load(&j->started)) pause_ms(1); pause_ms(120); CHECK(!atomic_load(&j->done)); return t; }
static void finish(pthread_t t,struct job *j,ssize_t expected,int e) { CHECK(!pthread_join(t,NULL)); CHECK(j->ret==expected); if(expected<0) CHECK(j->error==e); }
static void blocking_read(void) { int w=op(DEV,O_WRONLY),r=op(DEV,O_RDONLY); struct job j={.fd=r,.len=5}; pthread_t t=start(&j); put(w,"HELLO",5); finish(t,&j,5,0); CHECK(!memcmp(j.b,"HELLO",5)); cl(w); cl(r); }
static void eof_wake(void) { int w=op(DEV,O_WRONLY),w2=op(DEV,O_WRONLY),r=op(DEV,O_RDONLY); struct job j={.fd=r,.len=1}; pthread_t t=start(&j); cl(w); pause_ms(120); CHECK(!atomic_load(&j.done)); cl(w2); finish(t,&j,0,0); cl(r); }
static void blocking_write(void) { char b[CAP]; int fd=op(DEV,O_RDWR); fill(fd,CAP); struct job j={.fd=fd,.wr=1,.len=1,.b={'X'}}; pthread_t t=start(&j); get(fd,b,1); finish(t,&j,1,0); get(fd,b,CAP); CHECK(b[CAP-1]=='X'); for(int i=0;i<CAP-1;i++) CHECK(b[i]=='F'); cl(fd); }
static void atomic_write(void) { char b[CAP]; int fd=op(DEV,O_RDWR); fill(fd,CAP-32); struct job j={.fd=fd,.wr=1,.len=64}; memset(j.b,'A',64); pthread_t t=start(&j); get(fd,b,16); pause_ms(120); CHECK(!atomic_load(&j.done)); get(fd,b,16); finish(t,&j,64,0); get(fd,b,CAP); for(int i=0;i<CAP-64;i++) CHECK(b[i]=='F'); for(int i=CAP-64;i<CAP;i++) CHECK(b[i]=='A'); cl(fd); }
static void nonblock(void) { char b[CAP]={0}; int r=op(DEV,O_RDONLY|O_NONBLOCK),w=op(DEV,O_WRONLY|O_NONBLOCK); err(read(r,b,1),EAGAIN); fill(w,CAP-32); err(write(w,b,64),EAGAIN); CHECK(write(w,b,100)==32); err(write(w,b,1),EAGAIN); get(r,b,CAP); for(int i=0;i<CAP-32;i++) CHECK(b[i]=='F'); cl(w); CHECK(read(r,b,1)==0); cl(r); }
static void handler(int s) { (void)s; }
static void signal_case(int wr) { struct sigaction sa={.sa_handler=handler}; sigemptyset(&sa.sa_mask); CHECK(!sigaction(SIGUSR1,&sa,NULL)); int fd=op(DEV,O_RDWR); if(wr) fill(fd,CAP); struct job j={.fd=fd,.wr=wr,.len=1,.b={'Z'}}; pthread_t t=start(&j); for(int i=0;i<50&&!atomic_load(&j.done);i++) { CHECK(!pthread_kill(t,SIGUSR1)); pause_ms(20); } finish(t,&j,-1,EINTR); if(wr) { char b[CAP]; get(fd,b,CAP); for(int i=0;i<CAP;i++) CHECK(b[i]=='F'); } cl(fd); }
static void fault_case(int wr) { long page=sysconf(_SC_PAGESIZE); CHECK(page>0); char *p=mmap(NULL,(size_t)page*2,PROT_READ|PROT_WRITE,MAP_PRIVATE|MAP_ANONYMOUS,-1,0); CHECK(p!=MAP_FAILED); memset(p,'X',(size_t)page); CHECK(!mprotect(p+page,(size_t)page,PROT_NONE)); char b[8]; int fd=op(DEV,O_RDWR|O_NONBLOCK); put(fd,"ABCD",4); if(wr) { err(syscall(SYS_write,fd,p+page,4),EFAULT); err(syscall(SYS_write,fd,p+page-2,4),EFAULT); } else { err(syscall(SYS_read,fd,p+page,4),EFAULT); err(syscall(SYS_read,fd,p+page-2,4),EFAULT); } get(fd,b,4); CHECK(!memcmp(b,"ABCD",4)); err(read(fd,b,1),EAGAIN); cl(fd); CHECK(!munmap(p,(size_t)page*2)); }
static void mask(int fd,short expected) { struct pollfd p={.fd=fd,.events=POLLIN|POLLOUT}; int n=poll(&p,1,0); CHECK(n==(expected?1:0)); CHECK(p.revents==expected); }
struct polljob { int fd; short events,revents; int ret; atomic_int started,done; };
static void *pollworker(void *arg) { struct polljob *j=arg; struct pollfd p={.fd=j->fd,.events=j->events}; atomic_store(&j->started,1); j->ret=poll(&p,1,3000); j->revents=p.revents; atomic_store(&j->done,1); return NULL; }
static pthread_t pollstart(struct polljob *j) { pthread_t t; atomic_init(&j->started,0); atomic_init(&j->done,0); CHECK(!pthread_create(&t,NULL,pollworker,j)); while(!atomic_load(&j->started)) pause_ms(1); pause_ms(120); CHECK(!atomic_load(&j->done)); return t; }
static void pollfinish(pthread_t t,struct polljob *j) { CHECK(!pthread_join(t,NULL)); CHECK(j->ret==1 && (j->revents&j->events)); }
static void poll_case(void) { char b[CAP]; int fd=op(DEV,O_RDWR); mask(fd,POLLOUT); struct polljob r={.fd=fd,.events=POLLIN}; pthread_t t=pollstart(&r); fill(fd,1); pollfinish(t,&r); mask(fd,POLLIN|POLLOUT); fill(fd,CAP-1); mask(fd,POLLIN); struct polljob w={.fd=fd,.events=POLLOUT}; t=pollstart(&w); get(fd,b,1); pollfinish(t,&w); mask(fd,POLLIN|POLLOUT); get(fd,b,CAP-1); mask(fd,POLLOUT); cl(fd); }
static void custom(void) { char b[256]; memset(b,'C',sizeof b); int fd=op(DEV,O_RDWR|O_NONBLOCK); CHECK(write(fd,b,sizeof b)==128); err(write(fd,b,1),EAGAIN); get(fd,b,128); for(int i=0;i<128;i++) CHECK(b[i]=='C'); cl(fd); }
static void seek_case(void) { int fd=op(DEV,O_RDWR); err(lseek(fd,0,SEEK_SET),ESPIPE); char x='x'; CHECK(read(fd,&x,0)==0); CHECK(write(fd,&x,0)==0); cl(fd); }
static void independent(void) { char b[4]; int a=op(DEV,O_RDWR|O_NONBLOCK),d=op("/dev/sbpipe1",O_RDWR|O_NONBLOCK); put(a,"ZERO",4); err(read(d,b,1),EAGAIN); put(d,"ONE!",4); get(a,b,4); CHECK(!memcmp(b,"ZERO",4)); get(d,b,4); CHECK(!memcmp(b,"ONE!",4)); cl(a); cl(d); }

/* Every successful write is a uniquely numbered 64-byte record. */
struct record { uint32_t magic,id; uint64_t seq; unsigned char payload[48]; };
_Static_assert(sizeof(struct record)==64,"record size");
struct seen { unsigned char *bits; size_t size; uint64_t total; };
static struct seen seen[4]; static uint64_t sent[4]; static pthread_mutex_t seen_lock=PTHREAD_MUTEX_INITIALIZER; static atomic_int stop_writers; static pthread_barrier_t ready;
static void sync_start(void) { int r=pthread_barrier_wait(&ready); CHECK(r==0 || r==PTHREAD_BARRIER_SERIAL_THREAD); }
static void make_record(struct record *r,unsigned id,uint64_t seq) { r->magic=0x53425049; r->id=id; r->seq=seq; for(size_t k=0;k<sizeof r->payload;k++) r->payload[k]=(unsigned char)((seq*131u+id*73u+k*19u)^(seq>>(k%8))); }
static void *stress_writer(void *arg) { unsigned id=*(unsigned *)arg; int fd=op(DEV,O_WRONLY); uint64_t seq=0; sync_start(); while(!atomic_load(&stop_writers)) { struct record r; make_record(&r,id,seq); put(fd,&r,sizeof r); seq++; } sent[id]=seq; cl(fd); return NULL; }
static void *stress_reader(void *arg) { (void)arg; int fd=op(DEV,O_RDONLY); sync_start(); for(;;) { struct record r,expected; ssize_t n=read(fd,&r,sizeof r); if(!n) break; CHECK(n==sizeof r); CHECK(r.magic==0x53425049 && r.id<4 && r.seq<UINT64_C(1000000000)); make_record(&expected,r.id,r.seq); CHECK(!memcmp(&r,&expected,sizeof r)); CHECK(!pthread_mutex_lock(&seen_lock)); struct seen *s=&seen[r.id]; size_t byte=(size_t)(r.seq/8); if(byte>=s->size) { size_t z=s->size?s->size:1024; while(z<=byte) z*=2; unsigned char *p=realloc(s->bits,z); CHECK(p); memset(p+s->size,0,z-s->size); s->bits=p; s->size=z; } unsigned char bit=(unsigned char)(1u<<(r.seq%8)); CHECK(!(s->bits[byte]&bit)); s->bits[byte]|=bit; s->total++; CHECK(!pthread_mutex_unlock(&seen_lock)); } cl(fd); return NULL; }
static void stress(void) { pthread_t w[4],r[4]; unsigned ids[]={0,1,2,3}; int guard=op(DEV,O_WRONLY); atomic_init(&stop_writers,0); CHECK(!pthread_barrier_init(&ready,NULL,9)); for(int i=0;i<4;i++) CHECK(!pthread_create(&r[i],NULL,stress_reader,NULL)); for(int i=0;i<4;i++) CHECK(!pthread_create(&w[i],NULL,stress_writer,&ids[i])); sync_start(); double t=now(); while(now()-t<60) pause_ms(100); atomic_store(&stop_writers,1); for(int i=0;i<4;i++) CHECK(!pthread_join(w[i],NULL)); cl(guard); for(int i=0;i<4;i++) CHECK(!pthread_join(r[i],NULL)); CHECK(!pthread_barrier_destroy(&ready)); uint64_t total=0; for(int i=0;i<4;i++) { CHECK(sent[i]>0 && sent[i]==seen[i].total); for(uint64_t k=0;k<sent[i];k++) CHECK(k/8<seen[i].size && (seen[i].bits[k/8]&(1u<<(k%8)))); printf("writer %d: sent=%llu received=%llu\n",i,(unsigned long long)sent[i],(unsigned long long)seen[i].total); total+=sent[i]; free(seen[i].bits); } printf("stress: 4 writers + 4 readers, %.2f seconds, %llu records, %llu bytes\n",now()-t,(unsigned long long)total,(unsigned long long)(total*64)); }
int main(int argc,char **argv) { CHECK(argc==2); drain(DEV); drain("/dev/sbpipe1"); const char *c=argv[1]; if(!strcmp(c,"fifo")) basic(); else if(!strcmp(c,"wrap")) wrap(); else if(!strcmp(c,"partial")) partial(); else if(!strcmp(c,"blocking_read")) blocking_read(); else if(!strcmp(c,"eof_wake")) eof_wake(); else if(!strcmp(c,"blocking_write")) blocking_write(); else if(!strcmp(c,"atomic_write")) atomic_write(); else if(!strcmp(c,"nonblock")) nonblock(); else if(!strcmp(c,"signal_read")) signal_case(0); else if(!strcmp(c,"signal_write")) signal_case(1); else if(!strcmp(c,"fault_read")) fault_case(0); else if(!strcmp(c,"fault_write")) fault_case(1); else if(!strcmp(c,"poll")) poll_case(); else if(!strcmp(c,"seek")) seek_case(); else if(!strcmp(c,"independent")) independent(); else if(!strcmp(c,"stress")) stress(); else if(!strcmp(c,"custom")) custom(); else CHECK(0); printf("PASS %s\n",c); return 0; }
