// sama live_sync - C11 live sync sensor
// 48kHz, 1024 frames = 21.33ms, PortAudio default source (monitor 57)
// Output: Time: Xs [LIVE_SYS] LABEL rms=.. cent=..k peak=..k sfm=.. crest=.. dt=..ms sync_err=..ms
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <math.h>
#include <time.h>
#include <portaudio.h>
#define SR 48000
#define N 1024
#define EXPECT_MS (1000.0 * N / SR)
static double t0 = 0, prev_ns = 0;
static long frames = 0;
static double now_ns(void){ struct timespec ts; clock_gettime(CLOCK_MONOTONIC, &ts); return (double)ts.tv_sec*1e9 + (double)ts.tv_nsec; }
static void fft(double *re, double *im, int n){
  for(int i=1, j=0; i<n; i++){ int bit=n>>1; for(; j & bit; bit>>=1) j ^= bit; j ^= bit;
    if(i < j){ double t=re[i]; re[i]=re[j]; re[j]=t; t=im[i]; im[i]=im[j]; im[j]=t; } }
  for(int len=2; len<=n; len<<=1){ double ang=-2.0*M_PI/len; double wr=cos(ang), wi=sin(ang);
    for(int i=0; i<n; i+=len){ double cwr=1, cwi=0;
      for(int k=0; k<len/2; k++){ int a=i+k, b=i+k+len/2; double br=re[b]*cwr - im[b]*cwi; double bi=re[b]*cwi + im[b]*cwr;
        re[b]=re[a]-br; im[b]=im[a]-bi; re[a]+=br; im[a]+=bi; double nwr=cwr*wr - cwi*wi; cwi=cwr*wi + cwi*wr; cwr=nwr; } } }
}
static int cb(const void *in, void *out, unsigned long fc, const PaStreamCallbackTimeInfo *ti, PaStreamCallbackFlags fl, void *ud){
  (void)out; (void)ti; (void)fl; (void)ud;
  const float *x = (const float*)in; if(!x) return paContinue;
  double t = now_ns(); if(frames==0){ t0=t; prev_ns=t; }
  double dt_ms = (t - prev_ns)/1e6; prev_ns=t; if(frames==0) dt_ms=EXPECT_MS;
  double sync_err = dt_ms - EXPECT_MS; double el = (t - t0)/1e9;
  double re[N], im[N]; double rms=0, peak=0;
  for(int i=0;i<N;i++){ double w=0.5*(1.0-cos(2.0*M_PI*i/(N-1))); double v=(double)x[i]*w; re[i]=v; im[i]=0; double a=(double)x[i]; rms+=a*a; if(fabs(a)>peak) peak=fabs(a); }
  rms=sqrt(rms/N); fft(re, im, N);
  double spec[N/2+1]; double sum=0, wsum=0, gsum=0;
  for(int k=0;k<=N/2;k++){ double m=sqrt(re[k]*re[k]+im[k]*im[k]); spec[k]=m; sum+=m; double f=(double)k*SR/N; wsum+=f*m; gsum+=log(m+1e-9); }
  double cent = sum>1e-9 ? wsum/sum : 0; int pk=0; for(int k=1;k<=N/2;k++) if(spec[k]>spec[pk]) pk=k;
  double peak_f=(double)pk*SR/N; double geo=exp(gsum/(N/2+1)); double arith=sum/(N/2+1)+1e-9; double sfm=geo/arith; double crest=rms>1e-9 ? peak/rms : 0;
  const char *label;
  if(rms < 0.02) label="SILENCE_NOISE";
  else if(sfm < 0.20 && crest < 8) label="MUSIC";
  else if(sfm > 0.55 || crest > 25) label="NON_MUSIC";
  else label="MIXED";
  const char *bright = cent > 4000 ? "HIGH_BRIGHT" : "MID_MELODY";
  printf("Time: %.2fs [LIVE_SYS] %s %s rms=%.4f cent-1:%.2fk peak=%.2fk sfm=%.2f crest=%.1f dt=%.1fms sync_err=%+.1fms\n", el, label, bright, rms, cent/1000.0, peak_f/1000.0, sfm, crest, dt_ms, sync_err);
  fflush(stdout); frames++; return paContinue;
}
int main(void){
  Pa_Initialize(); PaStream *st;
  Pa_OpenDefaultStream(&st, 1, 0, paFloat32, SR, N, cb, NULL);
  Pa_StartStream(st); printf("sama live_sync 48kHz %d frames %.2fms - Ctrl+C to stop\n", N, EXPECT_MS); fflush(stdout);
  while(1) Pa_Sleep(1000); return 0;
}
