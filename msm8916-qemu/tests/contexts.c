/*
 * Program for contexts.py, the first process of a Linux: measures what changes
 * of the process cost, then looks for translations that should be gone.
 * Every process has the same addresses, with its own values in the pages.
 */
#define _GNU_SOURCE
#include <pthread.h>
#include <sched.h>
#include <setjmp.h>
#include <signal.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/reboot.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>
#define PG 4096
static double now(void){struct timespec t;clock_gettime(CLOCK_MONOTONIC,&t);return t.tv_sec+t.tv_nsec/1e9;}
static _Atomic long*cnt;static double BT=4,ST=18;
static void bench(const char*name,int n,void(*f)(int,double)){cnt[0]=0;double e=now()+BT;for(int i=0;i<n;i++)if(!fork()){f(i,e);_exit(0);}while(wait(0)>0);printf("BENCH %-10s %.0f/s\n",name,cnt[0]/BT);fflush(stdout);}
static void b_pipe(int i,double e){int a[2],b[2];pipe(a);pipe(b);char c=0;char*m=mmap(0,64*PG,3,MAP_PRIVATE|MAP_ANONYMOUS,-1,0);
 if(!fork()){close(a[1]);close(b[0]);while(read(a[0],&c,1)==1){for(int k=0;k<64;k++)m[k*PG]++;write(b[1],&c,1);}_exit(0);}
 close(a[0]);close(b[1]);long n=0;while(now()<e){for(int k=0;k<64;k++)m[k*PG]++;write(a[1],&c,1);read(b[0],&c,1);n+=2;}cnt[0]+=n;}
static void b_fork(int i,double e){long n=0;while(now()<e){pid_t p=fork();if(!p)_exit(0);waitpid(p,0,0);n++;}cnt[0]+=n;}
static void b_map(int i,double e){long n=0;while(now()<e){char*m=mmap(0,8*PG,3,MAP_PRIVATE|MAP_ANONYMOUS,-1,0);for(int k=0;k<8;k++)m[k*PG]=1;munmap(m,8*PG);n++;}cnt[0]+=n;}
static void b_cpu(int i,double e){long n=0;uint32_t x=i+1;static uint32_t t[65536];while(now()<e){for(int k=0;k<100000;k++){x^=x<<13;x^=x>>17;x^=x<<5;t[x&65535]+=x;}n++;}cnt[0]+=n;}
/* ---- stress */
#define BASE ((char*)0x5000000000UL)
#define NP 48
static sigjmp_buf __thread jb;static __thread volatile int armed;
static void segv(int s,siginfo_t*i,void*c){if(armed){armed=0;siglongjmp(jb,1);}printf("FAIL unexpected signal %d at %p\n",s,i->si_addr);fflush(stdout);_exit(3);}
static void fail(const char*w,long a,long b){printf("FAIL %s: %lx instead of %lx (pid %d)\n",w,a,b,getpid());fflush(stdout);_exit(2);}
static unsigned rnd(unsigned*s){*s^=*s<<13;*s^=*s>>17;*s^=*s<<5;return *s;}
static void code(uint32_t*c,unsigned v){c[0]=0x52800000|(v&0xffff)<<5;c[1]=0xd65f03c0;__builtin___clear_cache((char*)c,(char*)(c+2));}
static void s_proc(int id,double e){unsigned s=id*7919+1;uint64_t v[NP];long n=0;
 char*m=mmap(BASE,NP*PG,3,MAP_PRIVATE|MAP_ANONYMOUS|MAP_FIXED,-1,0);uint32_t*x=mmap(BASE+0x1000000,4*PG,7,MAP_PRIVATE|MAP_ANONYMOUS|MAP_FIXED,-1,0);
 unsigned cv[4];for(int k=0;k<NP;k++){v[k]=((uint64_t)id<<32)|k;*(uint64_t*)(m+k*PG)=v[k];}for(int k=0;k<4;k++){cv[k]=id*100+k;code(x+k*PG/4,cv[k]);}
 while(now()<e){for(int r=0;r<30;r++){unsigned k=rnd(&s)%NP;uint64_t*p=(uint64_t*)(m+k*PG);
  if(*p!=v[k])fail("private page",*p,v[k]);
  if(*(uint64_t*)((uintptr_t)p|0xb4UL<<56)!=v[k])fail("tagged address",0,v[k]);
  switch(rnd(&s)%9){
  case 0:case 1:v[k]+=1UL<<40;*p=v[k];break;
  case 2:madvise(p,PG,MADV_DONTNEED);if(*p)fail("after DONTNEED",*p,0);if(*(uint64_t*)((uintptr_t)p|0xb4UL<<56))fail("tagged after DONTNEED",1,0);*p=v[k];break;
  case 3:mmap(p,PG,3,MAP_PRIVATE|MAP_ANONYMOUS|MAP_FIXED,-1,0);if(*p)fail("after mmap",*p,0);*p=v[k];break;
  case 4:mprotect(p,PG,PROT_READ);if(!sigsetjmp(jb,1)){armed=1;*(volatile uint64_t*)p=5;armed=0;fail("wrote a read-only page",5,0);}mprotect(p,PG,3);if(*p!=v[k])fail("after mprotect",*p,v[k]);break;
  case 5:{pid_t c=fork();if(!c){if(*p!=v[k])fail("child",*p,v[k]);*p=~0UL;for(int q=0;q<4;q++)if(((unsigned(*)(void))(x+q*PG/4))()!=(cv[q]&0xffff))fail("child code",0,cv[q]);_exit(*p==~0UL?0:4);}
   *p=v[k]=v[k]+(1UL<<40);int st;waitpid(c,&st,0);if(st)_exit(5);if(*p!=v[k])fail("parent after fork",*p,v[k]);break;}
  case 6:{unsigned q=rnd(&s)%4;cv[q]+=17;code(x+q*PG/4,cv[q]);break;}
  case 7:sched_yield();break;
  case 8:{unsigned j=rnd(&s)%NP;if(j!=k){mremap(m+j*PG,PG,PG,MREMAP_MAYMOVE|MREMAP_FIXED,p);if(*p!=v[j])fail("after mremap",*p,v[j]);v[k]=v[j];mmap(m+j*PG,PG,3,MAP_PRIVATE|MAP_ANONYMOUS|MAP_FIXED,-1,0);v[j]=*(uint64_t*)(m+j*PG);if(v[j])fail("moved page",v[j],0);v[j]=((uint64_t)id<<32)|j;*(uint64_t*)(m+j*PG)=v[j];}break;}}
  unsigned q=rnd(&s)%4,g=((unsigned(*)(void))(x+q*PG/4))();if(g!=(cv[q]&0xffff))fail("code",g,cv[q]&0xffff);}
  if(rnd(&s)%8==0){cpu_set_t c;CPU_ZERO(&c);CPU_SET(rnd(&s)%8,&c);sched_setaffinity(0,sizeof c,&c);}n++;}
 cnt[0]+=n;}
/* threads: what one of them maps, all the others must see at once */
static _Atomic uint64_t pub;static double te;static char*tm_;
static void*rd(void*a){long n=0;while(now()<te)for(int r=0;r<200;r++){uint64_t p=pub;if(!sigsetjmp(jb,1)){armed=1;uint64_t v=*(volatile uint64_t*)tm_;armed=0;if(v<p)fail("stale page in a thread",v,p);n++;}}cnt[1]+=n;return 0;}
static void s_thr(int id,double e){te=e;tm_=mmap(BASE,PG,3,MAP_PRIVATE|MAP_ANONYMOUS|MAP_FIXED,-1,0);pthread_t t[5];for(int i=0;i<5;i++)pthread_create(t+i,0,rd,0);uint64_t n=0;
 while(now()<e){char*q=mmap(0,PG,3,MAP_PRIVATE|MAP_ANONYMOUS,-1,0);*(uint64_t*)q=++n;mremap(q,PG,PG,MREMAP_MAYMOVE|MREMAP_FIXED,tm_);pub=n;if(n%16==0)usleep(100);}for(int i=0;i<5;i++)pthread_join(t[i],0);cnt[2]+=n;}
/* one process that changes cpus; others make its translations wait there */
static void on(int c){cpu_set_t s;CPU_ZERO(&s);CPU_SET(c,&s);if(sched_setaffinity(0,sizeof s,&s))fail("affinity",c,0);for(int i=0;i<2;i++)sched_yield();}
static void s_hop(int id,double e){int N=sysconf(_SC_NPROCESSORS_ONLN);unsigned s=id*31+7;uint64_t n=(uint64_t)id<<32;long c=0;
 char*m=mmap(BASE,1024*PG,3,MAP_PRIVATE|MAP_ANONYMOUS|MAP_FIXED,-1,0);uint32_t*x=mmap(BASE+0x1000000,PG,7,MAP_PRIVATE|MAP_ANONYMOUS|MAP_FIXED,-1,0);madvise(m,1024*PG,MADV_NOHUGEPAGE);
 while(now()<e){int a=rnd(&s)%N,b=(a+1+rnd(&s)%(N-1))%N;uint64_t*p=(uint64_t*)(m+rnd(&s)%1024*PG);unsigned v=rnd(&s)&0xffff;
  on(a);*p=++n;code(x,v);on(b);if(*p!=n)fail("hop",*p,n);if(((unsigned(*)(void))x)()!=v)fail("hop code",0,v);
  on(a);v=(v+1)&0xffff;code(x,v);unsigned g=((unsigned(*)(void))x)();if(g!=v)fail("code after hop",g,v);
  on(b);mmap(p,PG,3,MAP_PRIVATE|MAP_ANONYMOUS|MAP_FIXED,-1,0);*p=++n;on(a);if(*p!=n)fail("page after hop",*p,n);
  on(b);madvise(m,1024*PG,MADV_DONTNEED);*p=++n;on(a);if(*p!=n)fail("range after hop",*p,n);
  on(b);int q[2],st;pipe(q);pid_t k=fork();if(!k){char z;read(q[0],&z,1);_exit(*p!=n);}on(a);*p=++n;write(q[1],"",1);waitpid(k,&st,0);close(q[0]);close(q[1]);if(st)fail("child after hop",st,0);c++;}
 cnt[3]+=c;}
static void s_yield(int i,double e){cpu_set_t c;CPU_ZERO(&c);CPU_SET(i,&c);sched_setaffinity(0,sizeof c,&c);while(now()<e)for(int k=0;k<50;k++)sched_yield();}
int main(void){setbuf(stdout,0);cnt=mmap(0,PG,3,MAP_SHARED|MAP_ANONYMOUS,-1,0);struct sigaction a={.sa_sigaction=segv,.sa_flags=SA_SIGINFO|SA_NODEFER};sigaction(SIGSEGV,&a,0);sigaction(SIGBUS,&a,0);sigaction(SIGILL,&a,0);
 printf("START %ld cpus\n",sysconf(_SC_NPROCESSORS_ONLN));
 bench("switch",12,b_pipe);bench("fork",8,b_fork);bench("map",8,b_map);bench("compute",8,b_cpu);
 cnt[0]=cnt[1]=cnt[2]=0;double e=now()+ST;int bad=0,st;for(int i=0;i<36;i++)if(!fork()){if(i<32)s_proc(i+1,e);else s_thr(i,e);_exit(0);}
 while(wait(&st)>0)bad+=st!=0;e=now()+12;{int N=sysconf(_SC_NPROCESSORS_ONLN);for(int i=0;i<N+4;i++)if(!fork()){if(i<4)s_hop(i+1,e);else s_yield(i-4,e);_exit(0);}}while(wait(&st)>0)bad+=st!=0;printf("HOPS %ld\n",cnt[3]);printf("STRESS rounds %ld reads %ld remaps %ld\nRESULT: %s\n",cnt[0],cnt[1],cnt[2],bad?"FAIL":"PASS");sync();reboot(RB_POWER_OFF);}
