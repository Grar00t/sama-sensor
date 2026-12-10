// make_mlp_weights v2 - stronger, local only, no network
// Writes 131 floats: W1 64 + B1 16 + W2 48 + B2 3
#include <stdio.h>
#include <string.h>
int main(int argc, char **argv){
  const char *out = argc>1 ? argv[1] : "/tmp/sama-weights.bin";
  float buf[131]; memset(buf,0,sizeof(buf));
  float *w1=buf, *b1=buf+64, *w2=buf+80, *b2=buf+128;
  for(int i=0;i<4;i++) w1[i*16+i]=1.0f;
  w1[2*16+4]=-1.0f; w1[3*16+5]=-1.0f;
  (void)b1;
  w2[2*3+0]=-20.0f; w2[3*3+0]=-10.0f;
  w2[2*3+2]=20.0f; w2[3*3+2]=10.0f;
  w2[0*3+1]=0.5f;
  b2[0]=8.0f; b2[1]=0.0f; b2[2]=-8.0f;
  FILE *f=fopen(out,"wb"); if(!f){ perror("open"); return 1; }
  fwrite(buf,sizeof(float),131,f); fclose(f);
  printf("wrote %s 131 floats %zu bytes\n", out, sizeof(buf));
  return 0;
}
