/* Standalone one-net stream, post[4], eligibility and protection per bundle. */
#include "scene_voc.h"
#include <stdio.h>
#include <stdlib.h>
int main(int argc,char **argv) {
    static struct scene_voc s;
    static float in[SMASK_HOP*2];
    FILE *f,*o,*features=NULL; void *blob; long n;
    if((argc!=4 && argc!=5) || !(f=fopen(argv[1],"rb"))) return 2;
    fseek(f,0,SEEK_END); n=ftell(f); rewind(f);
    if(n<0 || !(blob=malloc((size_t)n))) return 2;
    if(fread(blob,1,(size_t)n,f)!=(size_t)n || scene_voc_init(&s,blob,(size_t)n)) return 1;
    fclose(f); free(blob); scene_voc_set_level_ref(&s,0);
    if(!(f=fopen(argv[2],"rb")) || !(o=fopen(argv[3],"wb"))) return 2;
    if(argc==5 && !(features=fopen(argv[4],"wb"))) return 2;
    while(fread(in,sizeof in,1,f)==1) {
        const int ready=scene_voc_control(&s,in,NULL);
        if(features && s.trunk.calls>=3) {
            int j; for(j=0;j<SMASK_FEAT;j++) fwrite(s.trunk.feat[j]+SMASK_PAD,SMASK_FBINS*sizeof(float),1,features);
        }
        if(ready) {fwrite(s.post,sizeof s.post,1,o); fwrite(s.elig,sizeof s.elig,1,o); fwrite(s.prot,sizeof s.prot,1,o);}
    }
    if(features) fclose(features);
    fclose(f); return fclose(o)?1:0;
}
