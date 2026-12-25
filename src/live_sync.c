#define _POSIX_C_SOURCE 199309L
#define _GNU_SOURCE 1
// sama live_sync - handcrafted features only: rms, centroid, peak, sfm, crest.
// Audio: try 48k, fallback 44.1k, fallback 16k. No network, no GPU required.
#include <stdio.h>
#include <math.h>
#include <time.h>
#include <string.h>
#include <stdlib.h>
#include <portaudio.h>
#ifndef M_PI
#define M_PI 3.14159265358979323846
#endif
#define FFTN 1024
#define C_CYAN "\033[36m"
#define C_YELLOW "\033[33m"
#define C_GREEN "\033[32m"
#define C_RED "\033[31m"
#define C_WHITE "\033[37m"
#define C_RESET "\033[0m"
static int SR=48000; static int N=768;
static float ring[2048]; static int ring_pos=0;
static double t0=0, prev_ns=0; static long frames=0;
static double now_ns(void){ struct timespec ts; clock_gettime(CLOCK_MONOTONIC,&ts); return (double)ts.tv_sec*1e9+(double)ts.tv_nsec; }
static void fft(double *re, double *im, int n){
  for(int i=1,j=0;i<n;i++){ int bit=n>>1; for(;j&bit;bit>>=1) j^=bit; j^=bit;
    if(i<j){ double t=re[i]; re[i]=re[j]; re[j]=t; t=im[i]; im[i]=im[j]; im[j]=t; } }
  for(int len=2;len<=n;len<<=1){ double ang=-2.0*M_PI/len; double wr=cos(ang), wi=sin(ang);
    for(int i=0;i<n;i+=len){ double cwr=1,cwi=0;
      for(int k=0;k<len/2;k++){ int a=i+k,b=i+k+len/2; double br=re[b]*cwr-im[b]*cwi; double bi=re[b]*cwi+im[b]*cwr;
        re[b]=re[a]-br; im[b]=im[a]-bi; re[a]+=br; im[a]+=bi; double nwr=cwr*wr-cwi*wi; cwi=cwr*wi+cwi*wr; cwr=nwr; } } }
}
static void analyze(void){
  double EXPECT_MS=1000.0*N/SR;
  double t=now_ns(); if(frames==0){ t0=t; prev_ns=t; }
  double dt_ms=(t-prev_ns)/1e6; prev_ns=t; if(frames==0) dt_ms=EXPECT_MS;
  double sync_err=dt_ms-EXPECT_MS; double el=(t-t0)/1e9;
  double mean=0; for(int i=0;i<N;i++) mean+=ring[i]; mean/=N;
  double rms=0, peak=0; for(int i=0;i<N;i++){ double a=(double)ring[i]-mean; rms+=a*a; if(fabs(a)>peak) peak=fabs(a); } rms=sqrt(rms/N);
  double re[FFTN], im[FFTN]; for(int i=0;i<FFTN;i++){ re[i]=0; im[i]=0; }
  for(int i=0;i<N;i++){ double w=0.5*(1.0-cos(2.0*M_PI*i/(N-1))); re[i]=((double)ring[i]-mean)*w; }
  fft(re,im,FFTN);
  int k_lo=1, k_hi=(int)(16000.0*FFTN/SR); if(k_hi>FFTN/2) k_hi=FFTN/2;
  double sum=0,wsum=0,gsum=0,mx=0; double mag[FFTN/2+1];
  for(int k=k_lo;k<=k_hi;k++){ double m=sqrt(re[k]*re[k]+im[k]*im[k]); mag[k]=m; sum+=m; double f=(double)k*SR/FFTN; wsum+=f*m; if(m>mx) mx=m; }
  double cent=sum>1e-12 ? wsum/sum : 0; int pk=k_lo; for(int k=k_lo+1;k<=k_hi;k++) if(mag[k]>mag[pk]) pk=k;
  double peak_f=(double)pk*SR/FFTN; double eps=mx*1e-4+1e-12; for(int k=k_lo;k<=k_hi;k++) gsum+=log(mag[k]+eps);
  double geo=exp(gsum/(k_hi-k_lo+1)); double arith=sum/(k_hi-k_lo+1)+eps; double sfm=geo/arith; double crest=rms>1e-9 ? peak/rms : 0;
  const char *label; if(rms<0.02) label="SILENCE_NOISE"; else if(sfm<0.20 && crest<8) label="MUSIC"; else if(sfm>0.55 || crest>25) label="NON_MUSIC"; else label="MIXED";
  const char *bright=cent>4000 ? "HIGH_BRIGHT" : "MID_MELODY";
  const char *sync_c=(sync_err>-2 && sync_err<2) ? C_GREEN : C_RED;
  printf("%s%.2fs %s[LIVE_SYS] %s %s %s rms=%.4f cent-1:%.2fk peak=%.2fk sfm=%.2f crest=%.1f dt=%.1fms %ssync_err=%+.1fms%s\n", C_WHITE, el, C_CYAN, label, bright, C_YELLOW, rms, cent/1000.0, peak_f/1000.0, sfm, crest, dt_ms, sync_c, sync_err, C_RESET);
  fflush(stdout); frames++;
}
static int cb(const void *in, void *out, unsigned long fc, const PaStreamCallbackTimeInfo *ti, PaStreamCallbackFlags fl, void *ud){
  (void)out; (void)ti; (void)fl; (void)ud; const float *x=(const float*)in; if(!x || fc==0) return paContinue;
  for(unsigned long i=0;i<fc;i++){ ring[ring_pos++]=(float)x[i]; if(ring_pos>=N){ ring_pos=0; analyze(); } }
  return paContinue;
}
int main(void){
  if(Pa_Initialize()!=paNoError){ fprintf(stderr,"live_sync: PortAudio init failed\n"); return 1; }
  PaStream *st=NULL; int rates[3]={48000,44100,16000};
  for(int i=0;i<3;i++){ if(Pa_OpenDefaultStream(&st,1,0,paFloat32,rates[i],0,cb,NULL)==paNoError){ SR=rates[i]; N=(int)(SR*0.016); if(N>2048) N=2048; printf("audio SR=%d N=%d\n",SR,N); break; } }
  if(!st){ fprintf(stderr,"live_sync: no input device at 48k/44.1k/16k - check PipeWire monitor\n"); Pa_Terminate(); return 1; }
  Pa_StartStream(st);
  printf("sama live_sync 48k/44.1k/16k, 16ms frames - Ctrl+C to stop\n"); fflush(stdout); while(1) Pa_Sleep(1000); return 0;
}
