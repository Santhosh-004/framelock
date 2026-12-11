/* 4 s drift/pacing test: 120 frames at 30 FPS, framelock limiter.h vs a
 * MangoHud-style relative nanosleep, same 14-22 ms busy workload, one 44 ms
 * hitch at frame 55. Build: cc -O2 -o trace trace.c -lm ; ./trace > run.csv */
#define _GNU_SOURCE
#include <stdio.h>
#include <stdlib.h>
#include <time.h>
#include "../limiter.h"
#define N 121
#define FPS 30.0
static void busy_ms(double ms){int64_t e=fl_now()+(int64_t)(ms*1e6);while(fl_now()<e)fl_cpu_relax();}
static double work(int i,unsigned*s){double w=14.0+8.0*(double)rand_r(s)/RAND_MAX; if(i==55)w=44.0; return w;}
int main(void){
  static int64_t a[N],b[N];
  fl_limiter L; fl_init(&L,FPS,1500*1000LL);
  unsigned s=42;
  for(int i=0;i<N;i++){busy_ms(work(i,&s)); a[i]=fl_tick(&L);}
  double T=1e9/FPS; s=42; int64_t last=fl_now();
  for(int i=0;i<N;i++){busy_ms(work(i,&s)); int64_t now=fl_now(); int64_t sl=(int64_t)T-(now-last);
    if(sl>0){struct timespec ts={0,(long)sl}; nanosleep(&ts,NULL);} last=fl_now(); b[i]=last;}
  double da=0,db=0; printf("frame,fl_ms,rel_ms,fl_drift,rel_drift\n");
  for(int i=1;i<N;i++){double ia=(a[i]-a[i-1])/1e6, ib=(b[i]-b[i-1])/1e6, t=T/1e6;
    if(ia<1.25*t) da+=ia-t;
    if(ib<1.25*t) db+=ib-t;
    printf("%d,%.4f,%.4f,%.4f,%.4f\n",i,ia,ib,da,db);}
  return 0;}
