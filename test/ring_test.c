/*
 * Tests of the flash cache's log (main/ring.c) on a computer, with simulated
 * NOR flash: writes only clear bits, erases set whole sectors to 0xFF, and a
 * power cut can stop a write part way.
 *
 *   cc -Wall -fsanitize=address,undefined -I main test/ring_test.c main/ring.c -o ring_test && ./ring_test
 */
#include "ring.h"
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
static uint8_t *fl; static uint32_t FS; static long cut=-1; /* bytes left before a power cut */
static int frd(void*c,uint32_t o,void*b,size_t n){assert(o+n<=FS);memcpy(b,fl+o,n);return 0;}
static int fwr(void*c,uint32_t o,const void*b,size_t n){assert(o+n<=FS);const uint8_t*s=b;
  for(size_t i=0;i<n;i++){ if(cut==0) return -1; if(cut>0) cut--; fl[o+i]&=s[i];} return 0;}
static int fer(void*c,uint32_t o,size_t n){assert(o%4096==0&&n%4096==0);memset(fl+o,0xFF,n);return 0;}
static struct ring_flash F;
static char t[256]; static uint8_t d[RING_DATA_MAX]; static size_t l;
static void mk(char*buf,int i,size_t *len){*len=(size_t)(20+i%300); for(size_t k=0;k<*len;k++) buf[k]=(char)(i+k);}
static int check(struct ring*r,int i){ char exp[400]; size_t el; int p=ring_peek(r,t,d,&l); if(p!=1) return p;
  char et[32]; snprintf(et,32,"k/%d",i); mk(exp,i,&el); assert(!strcmp(t,et)); assert(l==el&&!memcmp(d,exp,el)); return 1;}
int main(void){
  FS=8*4096; fl=malloc(FS); memset(fl,0x5A,FS); /* garbage, not erased */
  F=(struct ring_flash){frd,fwr,fer,NULL,FS};
  struct ring r; assert(ring_open(&r,&F,NULL)==0); assert(ring_peek(&r,t,d,&l)==0);
  char buf[400],tp[32]; size_t n;
  /* append 50, read 20 */
  for(int i=0;i<50;i++){mk(buf,i,&n);snprintf(tp,32,"k/%d",i);assert(ring_append(&r,tp,buf,n)==0);}
  for(int i=0;i<20;i++){assert(check(&r,i)==1);ring_consume(&r);}
  struct ring_pos saved=r.rd;
  /* reopen with saved pos */
  assert(ring_open(&r,&F,&saved)==0);
  for(int i=20;i<50;i++){assert(check(&r,i)==1);ring_consume(&r);}
  assert(ring_peek(&r,t,d,&l)==0); assert(ring_pending_bytes(&r)==0);
  /* reopen without pos: starts from oldest kept */
  assert(ring_open(&r,&F,NULL)==0); assert(check(&r,0)==1);
  /* wrap: fill well past capacity without reading */
  assert(ring_open(&r,&F,&saved)==0);
  int i;
  for(i=50;i<400;i++){mk(buf,i,&n);snprintf(tp,32,"k/%d",i);assert(ring_append(&r,tp,buf,n)==0);}
  printf("dropped %u oldest %u wr %u/%u rd %u/%u pending %u\n",r.dropped,r.oldest_seq,r.wr.seq,r.wr.off,r.rd.seq,r.rd.off,ring_pending_bytes(&r));
  assert(r.dropped>0);
  /* the remaining ones are a contiguous run ending at 399 */
  int first=-1,cnt=0; while(ring_peek(&r,t,d,&l)==1){int k=atoi(t+2); if(first<0) first=k; assert(k==first+cnt); assert(check(&r,k)==1); ring_consume(&r); cnt++;}
  printf("kept %d..%d (%d); dropped+kept-from-30=%u\n",first,first+cnt-1,cnt,r.dropped+cnt);
  assert(first+cnt-1==399); assert((int)r.dropped + cnt == 380); /* unsent: 20..399 */
  /* reopen: write position recovered, new records follow */
  struct ring_pos p2=r.rd; assert(ring_open(&r,&F,&p2)==0); assert(ring_peek(&r,t,d,&l)==0);
  mk(buf,400,&n); assert(ring_append(&r,"k/400",buf,n)==0); assert(check(&r,400)==1); ring_consume(&r);
  /* power cut in the middle of a record */
  mk(buf,401,&n); cut=30; assert(ring_append(&r,"k/401",buf,n)==-1); cut=-1;
  p2=r.rd; assert(ring_open(&r,&F,&p2)==0);
  assert(ring_peek(&r,t,d,&l)==0); /* torn record skipped */
  mk(buf,402,&n); assert(ring_append(&r,"k/402",buf,n)==0); assert(check(&r,402)==1); ring_consume(&r);
  assert(ring_peek(&r,t,d,&l)==0);
  /* power cut after header only, reopen */
  mk(buf,403,&n); cut=12; ring_append(&r,"k/403",buf,n); cut=-1;
  p2=r.rd; assert(ring_open(&r,&F,&p2)==0); assert(ring_peek(&r,t,d,&l)==0);
  mk(buf,404,&n); assert(ring_append(&r,"k/404",buf,n)==0); assert(check(&r,404)==1);
  /* too big */
  static uint8_t big[5000]; assert(ring_append(&r,"x",big,4080)==-2); assert(ring_append(&r,"x",big,RING_DATA_MAX-1)==0);
  ring_consume(&r); assert(ring_peek(&r,t,d,&l)==1 && l==RING_DATA_MAX-1); ring_consume(&r); assert(ring_peek(&r,t,d,&l)==0);
  /* drop while peeked */
  for(i=500;i<520;i++){mk(buf,i,&n);snprintf(tp,32,"k/%d",i);ring_append(&r,tp,buf,n);}
  assert(check(&r,500)==1);
  for(i=520;i<700;i++){mk(buf,i,&n);snprintf(tp,32,"k/%d",i);assert(ring_append(&r,tp,buf,n)==0);}
  ring_consume(&r); /* must not move rd back into erased data */
  assert(ring_peek(&r,t,d,&l)==1); printf("after drop-while-peeked next is %s\n",t);
  assert(ring_crc32("123456789",9)==0xCBF43926u);
  puts("ring tests passed"); return 0; }
