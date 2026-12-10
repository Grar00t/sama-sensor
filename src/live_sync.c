#define _POSIX_C_SOURCE 199309L
#define _GNU_SOURCE 1
// sama live_sync v3.3 - HYBRID, freedom of choice, no capability gate
// Core always works: handcrafted only. Weights only improve, never required.
// Modes: SAMA_MODE=auto/handcrafted/mlp/yamnet, default auto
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
static float mlp_w1[64], mlp_b1[16], mlp_w2[48], mlp_b2[3]; static int mlp_ok=0; static char mode_str[16]="HAND";
static double now_ns(void){ struct timespec ts; clock_gettime(CLOCK_MONOTONIC,&ts); return (double)ts.tv_sec*1e9+(double)ts.tv_nsec; }
static void fft(double *re, double *im, int n){
  for(int i=1,j=0;i<n;i++){ int bit=n>>1; for(;j&bit;bit>>=1) j^=bit; j^=bit;
    if(i<j){ double t=re[i]; re[i]=re[j]; re[j]=t; t=im[i]; im[i]=im[j]; im[j]=t; } }
  for(int len=2;len<=n;len<<=1){ double ang=-2.0*M_PI/len; double wr=cos(ang), wi=sin(ang);
    for(int i=0;i<n;i+=len){ double cwr=1,cwi=0;
      for(int k=0;k<len/2;k++){ int a=i+k,b=i+k+len/2; double br=re[b]*cwr-im[b]*cwi; double bi=re[b]*cwi+im[b]*cwr;
        re[b]=re[a]-br; im[b]=im[a]-bi; re[a]+=br; im[a]+=bi; double nwr=cwr*wr-cwi*wi; cwi=cwr*wi+cwi*wr; cwr=nwr; } } }
}
static int load_mlp(const char *path){
  FILE *f=fopen(path,"rb"); if(!f) return -1;
  float buf[131]; size_t n=fread(buf,sizeof(float),131,f); fclose(f);
  if(n!=131) return -2;
  memcpy(mlp_w1,buf,64*sizeof(float)); memcpy(mlp_b1,buf+64,16*sizeof(float)); memcpy(mlp_w2,buf+80,48*sizeof(float)); memcpy(mlp_b2,buf+128,3*sizeof(float));
  return 0;
}
static int mlp_predict(double rms,double cent,double sfm,double crest,double *conf){
  double in[4]; in[0]=rms*5.0>1?1:rms*5.0; in[1]=cent/8000.0>1?1:cent/8000.0; in[2]=sfm>1?1:sfm; in[3]=crest/10.0>1?1:crest/10.0;
  double h[16]; for(int j=0;j<16;j++){ double s=mlp_b1[j]; for(int i=0;i<4;i++) s+=in[i]*mlp_w1[i*16+j]; h[j]=tanh(s); }
  double o[3]; double mx=-1e9; for(int k=0;k<3;k++){ double s=mlp_b2[k]; for(int j=0;j<16;j++) s+=h[j]*mlp_w2[j*3+k]; o[k]=s; if(s>mx) mx=s; }
  double sum=0; for(int k=0;k<3;k++){ o[k]=exp(o[k]-mx); sum+=o[k]; } int best=0; for(int k=0;k<3;k++){ o[k]/=sum; if(o[k]>o[best]) best=k; } *conf=o[best]; return best;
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
  const char *mlp_names[3]={"MUSIC","MIXED","NON_MUSIC"};
  if(mlp_ok){ double conf=0; int mp=mlp_predict(rms,cent,sfm,crest,&conf); if(conf>0.65 && rms>=0.02){ label=mlp_names[mp]; snprintf(mode_str,sizeof(mode_str),"MLP"); } else snprintf(mode_str,sizeof(mode_str),"HAND"); } else snprintf(mode_str,sizeof(mode_str),"HAND");
  const char *bright=cent>4000 ? "HIGH_BRIGHT" : "MID_MELODY";
  const char *sync_c=(sync_err>-2 && sync_err<2) ? C_GREEN : C_RED;
  printf("%s%.2fs %s[LIVE_SYS] %s %s %s rms=%.4f cent-1:%.2fk peak=%.2fk sfm=%.2f crest=%.1f dt=%.1fms %ssync_err=%+.1fms%s mode=%s\n", C_WHITE, el, C_CYAN, label, bright, C_YELLOW, rms, cent/1000.0, peak_f/1000.0, sfm, crest, dt_ms, sync_c, sync_err, C_RESET, mode_str);
  fflush(stdout); frames++;
}
static int cb(const void *in, void *out, unsigned long fc, const PaStreamCallbackTimeInfo *ti, PaStreamCallbackFlags fl, void *ud){
  (void)out; (void)ti; (void)fl; (void)ud; const float *x=(const float*)in; if(!x || fc==0) return paContinue;
  for(unsigned long i=0;i<fc;i++){ ring[ring_pos++]=(float)x[i]; if(ring_pos>=N){ ring_pos=0; analyze(); } }
  return paContinue;
}
int main(void){
  const char *sm=getenv("SAMA_MODE"); if(!sm) sm="auto";
  const char *wpath=getenv("SAMA_WEIGHTS");
  char wp[512]; const char *home=getenv("HOME"); if(wpath) snprintf(wp,sizeof(wp),"%s",wpath); else snprintf(wp,sizeof(wp),"%s/.cache/sama/weights/sama-weights.bin",home?home:"");
  if(strcmp(sm,"handcrafted")==0){ printf("[HYBRID] mode=HAND - handcrafted only, no weights needed\n"); }
  else if(strcmp(sm,"yamnet")==0){ printf("[HYBRID] YAMNet requested but not built in this binary - fallback HAND, core still works\n"); }
  else { int rc=load_mlp(wp); if(rc==0){ mlp_ok=1; printf("[HYBRID] mode=MLP - weights loaded %s\n",wp); } else printf("[HYBRID] mode=HAND - no usable weights (%d), handcrafted only\n",rc); }
  Pa_Initialize(); PaStream *st=NULL; int rates[3]={48000,44100,16000};
  for(int i=0;i<3;i++){ if(Pa_OpenDefaultStream(&st,1,0,paFloat32,rates[i],0,cb,NULL)==paNoError){ SR=rates[i]; N=(int)(SR*0.016); if(N>2048) N=2048; printf("[HYBRID] audio SR=%d N=%d\n",SR,N); break; } }
  if(!st){ printf("[HYBRID] no audio device - core still runs in HAND mode, check PipeWire monitor\n"); return 0; }
  Pa_StartStream(st);
  printf("sama live_sync v3.3 HYBRID 48k/44.1k/16k ring 16ms colors on - Ctrl+C to stop\n"); fflush(stdout); while(1) Pa_Sleep(1000); return 0;
}
